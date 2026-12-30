// Copyright (c) 2026, the yah264 authors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Rate control: the frame-level complexity inputs, the bits models, the
// pipelined decide/account (rcp), the VBV clip, burst gate and plan, the CRF
// head, the RF2 opening and the row-brake budget note. Moved out of encoder.c
// on 2026-10-04 (v2 subsystems item 3, step 3c); rate.h is the
// interface both files share.

#include <limits.h>
#include "../common/env.h"
#include "../common/iprof.h"
#include "rcreplay.h"
#include "encoder.h"
#include "rate.h"
#include "control.h"
#include "../dsp/interp.h"
#include "../common/threadpool.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>

/* Does anything read the zero-motion complexity below this frame? The ABR
 * and VBV bits models and the 2-pass stats line do; CRF on
 * its own reads only the lowres one, so it skips the full-resolution pass. */
static int rc_cplx_wanted(const yah264_encoder_t *e)
{
    return e->abr_on || e->vbv_on || e->tp_pass || e->tp_fp;
}

static int tp_floor_bound(const yah264_encoder_t *e, int i);
static int tp_floor_content(const yah264_encoder_t *e, int i);
static int tp_unfloored_content(const yah264_encoder_t *e, int i);

/* Pass-1 bits per macroblock under which a frame is nearly all skip: its
 * bits do not scale with the quantiser (the plan bias and the floor). */
#define TP_LOBITS     4.0

/* Cheap per-frame complexity: summed 4x4 SATD of the source against a flat
 * per-block DC (intra frames, spatial texture) or against the list-0 reference at
 * zero motion (inter frames, temporal residual). A lookahead-lite proxy for how
 * many bits frame will need, used to set its QP before it is encoded. */
static double frame_complexity(yah264_encoder_t *e, pixel *const src[3], int intra)
{
    int ss = e->pstride[0], rs = e->pstride[0];
    const pixel *s = src[0], *r = e->ref[0];
    long total = 0;
    for (int y = 0; y + 4 <= e->height; y += 4)
        for (int x = 0; x + 4 <= e->width; x += 4) {
            const pixel *sb = s + y * ss + x;
            if (intra) {
                int sum = 0;
                for (int j = 0; j < 4; j++)
                    for (int i = 0; i < 4; i++) sum += sb[j * ss + i];
                pixel flat[16];
                int m = (sum + 8) >> 4;
                for (int k = 0; k < 16; k++) flat[k] = (pixel)m;
                total += y264_dsp.satd4x4(sb, ss, flat, 4);
            } else {
                total += y264_dsp.satd4x4(sb, ss, r + y * rs + x, rs);
            }
        }
    /* on the 8-bit scale, where the opening fits and the bits model were fitted */
    return (double)(total >> (Y264_BIT_DEPTH - 8)) + 1.0;
}

/* ME-compensated frame complexity for CRF: the sum over MBs of the lowres
 * min(intra, best-inter) cost that lowres_analyse just cached for this frame.
 * Unlike frame_complexity above (zero-motion full-res SATD, which conflates
 * motion with coding difficulty and reads foreman ~= ducks), this reflects
 * post-motion-compensation cost, so hard and easy content separate and the
 * qcomp curve can actually spread QP across them. */
double frame_complexity_me(const yah264_encoder_t *e)
{
    long total = 0;
    int n = e->width_in_mbs * e->height_in_mbs;
    for (int i = 0; i < n; i++) {
        int ic = e->lr_intra[i], pc = e->lr_inter[i];
        total += ic < pc ? ic : pc;
    }
    return (double)total + 1.0;
}

/* The arriving anchor's lowres min(intra, inter) cost against the previous
 * anchor, from the lookahead's anchor leg; 0 for a key or when there is none. */
double anchor_leg_cost(const yah264_encoder_t *e)
{
    const struct la_entry *ae = e->cur_la_en;
    if (!ae || !ae->is_anchor || ae->is_idr || !ae->aleg_have || !ae->leg[LR_LEG_ANCHOR] || !ae->d_intra)
        return 0.0;
    long ca = 0;
    int n = e->width_in_mbs * e->height_in_mbs;
    for (int i = 0; i < n; i++) {
        long ic = ae->d_intra[i], pc = ae->leg[LR_LEG_ANCHOR][i].d_inter;
        ca += ic < pc ? ic : pc;
    }
    return (double)ca;
}

/* Lowres INTRA cost sum: pure source energy, no recon, never collapses. The
 * rcp VBV bits model runs on this -- min(intra, inter) reads ~0 on static or
 * noise-vs-motion content (samsung's sparkle anchors: cme ~tiny, actual 3
 * Mbit) and a blind model is exactly what VBV cannot afford. Level
 * differences per type (a B at the same energy costs far less than a P) are
 * absorbed by the per-type scale calibration. */
double frame_complexity_ilr(const yah264_encoder_t *e)
{
    long total = 0;
    int n = e->width_in_mbs * e->height_in_mbs;
    for (int i = 0; i < n; i++)
        total += e->lr_intra[i];
    return (double)total + 1.0;
}

/* Complexity-driven ABR: predict the QP that hits (buffer-corrected) target
 * from the frame's complexity and a calibrated bits-vs-qscale scale, then set it
 * before encoding. Proactive, so scene changes are handled without a frame of lag. */
/* Per-type bits->qscale scale, falling back to any calibrated type (then 1.0)
 * until this frame type has been coded once. I/P/B have very different
 * bits-per-complexity, so a shared scale mispredicts (esp. costly I frames). */
/* The ABR/CRF decide complexity is frame_complexity_me, min(intra, inter)
 * summed, and it COLLAPSES on static or noise-vs-motion content. The comment on
 * frame_complexity_ilr has recorded this since the VBV round ("samsung's
 * sparkle anchors: cme ~tiny, actual 3 Mbit"), but the floored hybrid built
 * there (cvi = max(cme, intra/4)) was wired to the VBV bits model ONLY, so the
 * ABR decide kept reading the raw signal. Measured on samsung, adjacent
 * same-type frames read C=41801 against C=896066 -- a 21x step that is not
 * content, and since q scales as C^0.4 it hands those frames about 10 QP for
 * nothing, which is most of the ABR ladder's oscillation.
 *
 * Floor at a FRACTION of cvi rather than at cvi: intra/4 sits above healthy cme
 * on samsung, so flooring at cvi itself pins every frame to the intra energy and
 * discards the motion signal -- the failure the ilr comment records as "sintel
 * regressed on it". The collapses read 25k-72k where healthy frames read 680k+,
 * so the floor only has to land between them.
 *
 * Self-BD against the unfloored build on the band ladders: samsung -4.94%,
 * sintel -0.36%, and the other eight clips byte-identical. Always on, at
 * 0.2 x cvi. */


/* The RF2 model: one-pass ABR as the CRF path plus a slowly adapted rate
 * factor. Under mb-tree the per-MB offsets carry the per-frame complexity,
 * so the anchor's base QP is one number for the whole stream, moved by two
 * terms:
 *
 *   the ledger. Each coded frame adds bits x qscale(its accounting QP) to
 *   rfm_work and one frame of target to rfm_owed. Under the model bits ~
 *   X / qscale, the qscale at which the frames coded so far would have
 *   spent exactly their target is rfm_work / rfm_owed, so that ratio is the
 *   ledger QP. It is self-normalising and has no gain to tune. (It once
 *   carried a constant per-encode divisor; a constant cancels out of the
 *   ratio everywhere except an open-time seed, so it is gone.) The ledger
 *   opens on one frame of prior at the opening QP (rf2_open_qp, else the
 *   intra fit rfm_open_intra_qp), and its QP may move at most a slew of
 *   qp_step per anchor decide (rfm_slew);
 *
 *   the feedback. The bits spent beyond the bits owed, over a window that
 *   grows with the square root of the coded duration and scales with
 *   --ratetol, mapped linearly to a bounded QP offset (rfm_feedback_qp).
 *
 * Mid-stream I frames take the decayed track of the P base QPs (itrk_*);
 * B frames take the anchor's base and frame_qp's cascade, exactly as the CRF
 * path. Needs mb-tree on (bframes > 0 or the IPPPP mb-tree); otherwise it
 * logs and falls back to the per-frame model. Every constant of the slew,
 * the feedback and the track was fitted on the ABR band and the capped-VBR
 * tracking cells; the values and how they were read sit with the knobs in
 * rc_knobs_resolve. */


static int rc_shared_nlive(const yah264_encoder_t *e)
{
    struct yah264_rc_shared *s = e->rc_shared;
    pthread_mutex_lock(&s->mx);
    int n = s->nlive;
    pthread_mutex_unlock(&s->mx);
    return n > 1 ? n : 1;
}

static void rc_shared_add(yah264_encoder_t *e, double cplx, double wanted,
                          double actual, double target)
{
    struct yah264_rc_shared *s = e->rc_shared;
    pthread_mutex_lock(&s->mx);
    s->cplx_sum += cplx; s->wanted += wanted;
    s->actual += actual; s->target += target;
    pthread_mutex_unlock(&s->mx);
}

static void rc_shared_get(const yah264_encoder_t *e, double *cplx, double *wanted,
                          double *actual, double *target)
{
    struct yah264_rc_shared *s = e->rc_shared;
    pthread_mutex_lock(&s->mx);
    *cplx = s->cplx_sum; *wanted = s->wanted;
    *actual = s->actual; *target = s->target;
    pthread_mutex_unlock(&s->mx);
}

/* --ratetol: how far ABR may drift from its target before the correction term
 * answers, as a fraction of the target bitrate. Resolved at open (e->ratetol)
 * from param.ratetol, with Y264_ABR_TOL overriding it -- the env knob keeps
 * winning over the flag, as every other pair does. 1.0 is the value every ABR
 * encode used before the flag existed, so the default is byte-identical to it;
 * an infinite tolerance makes the correction factor exactly 1 and takes the
 * term out. */
static double abr_tol(const yah264_encoder_t *e)
{
    return e->ratetol > 0.0 ? e->ratetol : 1.0;
}

/* The feedback window, in bits: --ratetol seconds of the target rate, times
 * rck.ovc_win, widened by the square root of the coded duration once that
 * passes rck.ovc_t0 seconds. An early error is answered quickly; the same
 * error late in a long encode is a small fraction of what has been spent and
 * is answered gently. `owed` is the target bits the ledger has accrued. */
static double rfm_window(const yah264_encoder_t *e, double owed)
{
    double bps = e->abr_target_bpf * (e->abr_fps > 0 ? e->abr_fps : 25.0);
    if (bps <= 0) return HUGE_VAL;
    double t = (owed + e->rfm_drop) / bps;
    double t0 = e->rck.ovc_t0;
    return e->rck.ovc_win * abr_tol(e) * bps * sqrt(t > t0 ? t : t0);
}

/* The feedback as a QP offset: linear in the error over the window, then
 * bounded on each side (rck.ovc_gain, ovc_lo, ovc_hi). Positive err (spent
 * more than owed) raises the QP. */
static double rfm_feedback_qp(const yah264_encoder_t *e, double err, double win)
{
    if (!(win > 0) || isinf(win)) return 0.0;
    double g = e->vbv_cbr ? (err > 0 ? e->rck.ovc_gain_cbr_up : e->rck.ovc_gain_cbr)
                          : (err > 0 ? e->rck.ovc_gain_up : e->rck.ovc_gain);
    double d = g * err / win;
    if (d < -e->rck.ovc_lo) d = -e->rck.ovc_lo;
    if (d > e->rck.ovc_hi) d = e->rck.ovc_hi;
    return d;
}

/* The ledger QP's slew limit: at most rck.rfm_slew x qp_step from the
 * previous decide's limited value. It
 * bounds the slow term only; the feedback is bounded on its own. What it
 * catches is a ledger that jumps because one frame dominates a young sum
 * (the opening I frame's bits landing on a ledger of one frame) or that
 * collapses on content that is nearly free (a black opening). */
static double rfm_slew_qp(const yah264_encoder_t *e, double qp, double ref, double mult)
{
    double s = mult * e->qp_step;
    if (qp < ref - s) qp = ref - s;
    if (qp > ref + s) qp = ref + s;
    return qp;
}

/* frames of the lookahead window the lowres opening fit reads, 0 when they
 * are too few for a median */
static int rf2_window(const yah264_encoder_t *e)
{
    return e->la_depth > 2 ? e->la_depth - 1 : 0;
}

/* pictures a second: under field coding the ledger counts fields */
static double rfm_pic_rate(const yah264_encoder_t *e)
{
    return (e->abr_fps > 0 ? e->abr_fps : 25.0) * (e->pvmul > 1 ? e->pvmul : 1);
}

/* with no window for the lowres fit the opening comes from the intra fit,
 * which can't see motion, and the opening slew reads a rising ledger as the
 * opening i's own cost. when the pictures coded after that i read far above
 * the slew, every picture costs what an i does (noise) and the ledger is
 * followed whole. the 12 qp margin sits clear of a cheap i refined by its
 * first p; noise reads about 19 over. */
static int rf2_dark(const yah264_encoder_t *e);
#define RFM_MISS_N  4.0
#define RFM_MISS_QP 12.0
static int rfm_open_miss(const yah264_encoder_t *e, double work, double owed, int shared)
{
    if (!e->rfm_open_fb || shared || e->vbv_cbr || e->tp_pass || rf2_window(e) > 0
        || rf2_dark(e) || e->rfm_open_owed < 0.0 || e->slew_ref[1] < 0.0)
        return 0;
    double bps = e->abr_target_bpf * rfm_pic_rate(e);
    if (bps <= 0.0 || (owed + e->rfm_drop) / bps >= e->rck.rfm_fb_t)
        return 0;
    double xw = work - e->rfm_open_work;
    double xo = owed - e->rfm_open_owed;
    double n = RFM_MISS_N * (e->pvmul > 1 ? e->pvmul : 1);
    if (xw <= 0.0 || xo < (n - 0.5) * e->abr_target_bpf)
        return 0;
    return 12.0 + 6.0 * log2(xw / xo) > e->slew_ref[1] + RFM_MISS_QP;
}

/* the ledger never forgets, and without that window nothing tells it the
 * content changed, so after a costly run it keeps that run's qp over what
 * follows. past the opening, a ledger more than RFM_REC_QP over the last
 * second's reading is scaled down to sit that far over it; a smaller margin
 * also pulls steady clips off their rate. what it drops is kept, with the
 * ledger qp it first cut from. once the last second reads no more than
 * RFM_REC_NEAR under that level again (a second of returning noise reads about
 * 4 under it after the decay) and RFM_REC_BACK over the ledger, the costly
 * content has come back: the history is restored, the ledger is followed
 * whole for that decide (the next burst would land at the cheap run's qp
 * otherwise), and the rule stays off, since content that alternates is what
 * the whole history is for. a merely costlier scene reads well under that
 * level and leaves the history alone. a capped encode keeps cutting: its
 * buffer already bounds the burst, and the restored history held it under
 * its rate. */
#define RFM_REC_QP   4.0
#define RFM_REC_BACK 2.0
#define RFM_REC_NEAR 6.0
static double rfm_recent(yah264_encoder_t *e, double work, double owed, int shared)
{
    double bps = e->abr_target_bpf * rfm_pic_rate(e);
    if (shared || e->vbv_cbr || e->tp_pass || rf2_window(e) > 0 || bps <= 0.0
        || owed <= 0.0 || work <= 0.0 || e->rfm_rec_work <= 0.0 || e->rfm_rec_state == 2
        || e->rfm_rec_owed < 0.5 * bps || (owed + e->rfm_drop) / bps < 2.0 * e->rck.rfm_fb_t)
        return work;
    double rq = 12.0 + 6.0 * log2(e->rfm_rec_work / e->rfm_rec_owed);
    double lq = 12.0 + 6.0 * log2(work / owed);
    if (e->rfm_rec_state == 1 && !e->vbv_on && rq > lq + RFM_REC_BACK
        && rq >= e->rfm_rec_qcut - RFM_REC_NEAR) {
        e->rfm_rec_state = 2;
        e->rfm_rec_jump = 1;
        e->rfm_work += e->rfm_rec_lost;
        e->rfm_rec_lost = 0.0;
        return e->rfm_work;
    }
    if (lq <= rq + RFM_REC_QP)
        return work;
    double cut = owed * pow(2.0, (rq + RFM_REC_QP - 12.0) / 6.0);
    if (e->rfm_rec_state == 0)
        e->rfm_rec_qcut = lq;
    e->rfm_rec_state = 1;
    e->rfm_rec_lost += e->rfm_work - cut;
    e->rfm_work = cut;
    return e->rfm_work;
}

/* After a non-B frame is accounted: the P track a mid-stream I frame takes
 * its base from (P frames only, decayed by rck.itrk_decay per P), and the
 * last two reference QPs the per-frame model's B frames read. */
static void rfm_note_coded(yah264_encoder_t *e, double qp, int type)
{
    if (type == 2) return;
    if (type == 1) {
        double d = e->rck.itrk_decay;
        e->itrk_qp = d * e->itrk_qp + qp;
        e->itrk_wt = d * e->itrk_wt + 1.0;
    }
    e->last_anchor_type = type;
    e->last_ref_qp[1] = e->last_ref_qp[0];
    e->last_ref_qp[0] = qp;
    if (e->last_ref_n < 2) e->last_ref_n++;
}

/* The base QP a mid-stream I frame takes from the P track, or -1 when the
 * track is off (rck.itrk_decay 0) or empty. */
static double rfm_itrk_qp(const yah264_encoder_t *e)
{
    if (e->rck.itrk_decay <= 0.0 || e->itrk_wt <= 0.0) return -1.0;
    return e->itrk_qp / e->itrk_wt;
}

/* a frame's mean luma over its coded black, on the 8-bit scale, from a
 * 4x4 subsample */
static double frame_luma_over_black(const yah264_encoder_t *e, pixel *const src[3])
{
    if (!src || !src[0]) return 255.0;
    int w = e->width, h = e->height, stride = e->pstride[0];
    uint64_t sum = 0; long n = 0;
    for (int y = 0; y < h; y += 4) {
        const pixel *row = src[0] + (size_t)y * stride;
        for (int x = 0; x < w; x += 4) sum += row[x];
        n += (w + 3) / 4;
    }
    double u = (double)(1 << (Y264_BIT_DEPTH - 8));
    double black = e->sps.vs_full_range ? 0.0 : 16.0 * u;
    return n ? ((double)sum / (double)n - black) / u : 255.0;
}

/* a dark frame: mean luma within 16 of coded black (8-bit scale); never
 * under CBR, which doesn't measure it */
static int rf2_dark(const yah264_encoder_t *e)
{
    return !e->vbv_cbr && e->rf2_cold && e->rf2_luma < 16.0;
}

/* set at the opening (rfm_open_qp): see rf2_open_iratio */
static int rf2_unpredictable(const yah264_encoder_t *e)
{
    return e->rf2_unpred;
}

/* --- the bits model (struct rc_bmodel, encoder.h) ---------------------- */

/* The type's k, else P's, else I's, else B's (a type not yet calibrated
 * borrows the nearest one), else `none`. */
static double rcbm_k(const struct rc_bmodel *m, int type, double none)
{
    if (m->have[type]) return m->k[type];
    if (m->have[1]) return m->k[1];           /* prefer P */
    if (m->have[0]) return m->k[0];
    if (m->have[2]) return m->k[2];
    return none;
}

/* The update every model uses for a per-frame ratio: a warm value moves 30%
 * toward the new measurement, a cold one snaps to it. */
static inline double rcbm_ema(int warm, double old, double v)
{
    return warm ? 0.7 * old + 0.3 * v : v;
}

/* ...and for a decayed sum (the complexity-weighted form): the old sum keeps
 * 70% and the new term adds in whole. */
static inline double rcbm_sum(int warm, double old, double v)
{
    return warm ? 0.7 * old + v : v;
}

/* --- the buffer ledger (struct rc_buffer, encoder.h) ------------------- */

/* One picture's interval, netted: deliver b->rate, remove `bits`, clamp to
 * [0, size]. The committed account and the pipeline's virtual fill walk use
 * it. *empty (when not NULL) reports a drain the clamp at 0 absorbed. */
static inline double rcbuf_step(const struct rc_buffer *b, double fill, double bits,
                                int *empty)
{
    fill += b->rate - bits;
    if (fill > b->size) fill = b->size;
    if (fill < 0) { fill = 0; if (empty) *empty = 1; }
    return fill;
}

/* The second half of a forward walk that removes a picture's bits first (so
 * the caller can test the low point) and then refills: deliver b->rate and
 * clamp at full. The burst gate and the burst plan use it. */
static inline double rcbuf_refill(const struct rc_buffer *b, double fill)
{
    fill += b->rate;
    if (fill > b->size) fill = b->size;
    return fill;
}

/* What would overflow if a picture of no bits were removed now: delivery past
 * the capacity. CBR spends it; capped VBR lets the delivery pause. */
static inline double rcbuf_overflow(const struct rc_buffer *b, double fill)
{
    return fill + b->rate - b->size;
}

/* --- the step limiters ------------------------------------------------- */

/* Between consecutive frames of one type, in the qscale domain: at most one
 * lstep up or down from the type's last qscale, widened by one more step on
 * the side the rate error asks for (widen_hi when over budget, else
 * widen_lo when under). The rate-factor decides and the 2-pass plan use it. */
double rcstep_qscale(double q, double last, double lstep,
                                   int widen_hi, int widen_lo)
{
    double lo = last / lstep, hi = last * lstep;
    if (widen_hi) hi *= lstep;
    else if (widen_lo) lo /= lstep;
    if (q < lo) q = lo;
    if (q > hi) q = hi;
    return q;
}

/* In the QP domain, between bounds the caller derives from a reference: the
 * running ABR QP's swing, or the regime a bits model was calibrated at. */
static inline double rcstep_qp(double qp, double lo, double hi)
{
    if (qp < lo) qp = lo;
    if (qp > hi) qp = hi;
    return qp;
}

/* The lowest QP a decide may take against a model's calibrated regime: the
 * model cannot extrapolate far below the QP it was measured at. */
static inline int rcbm_qp_floor(const struct rc_bmodel *m, int type, int qpd)
{
    return (int)lround(m->qp[type]) - qpd;
}

static double abr_scale_for(yah264_encoder_t *e, int type)
{
    return rcbm_k(&e->bm_abr, type, 1.0);
}



/* Constant rate factor on absolute complexity: the base QP tracks the
 * blurred anchor complexity against a resolution-scaled constant,
 * qp = crf + SLOPE * log2(Cblur / (BASE * mbs)), so complex clips run a higher
 * average QP at the same CRF and easy clips a lower one (qcompress).
 *
 * Cblur is the ME-compensated lowres cost (frame_complexity_me: sum of per-MB
 * min(intra, best-inter)). The earlier build
 * fed the zero-motion full-res SATD here, which conflated motion with coding
 * difficulty (foreman ~= ducks) and, with a base tuned to that ~9000/MB scale,
 * collapsed CRF to ~constant-QP-at-crf -- it spent 2-3x the reference encoder's
 * bits at equal CRF, worse on
 * complex content. On the ME signal foreman P sits at ~820/MB and ducks ~1160.
 *
 * BASE (140/MB) and SLOPE (1.8) are calibrated so crf tracks the reference
 * encoder's output bitrate at the same --crf across foreman/akiyo/mobile/ducks/
 * park_joy (0.9-1.6x, VMAF within ~+/-2 on the complex end). A slope of
 * 6*(1-qcomp) = 2.4 at the default qcomp 0.6 over-penalized complex clips here
 * (mobile lost ~5 VMAF), so the swept 1.8 stands. The blur track follows P
 * anchors only: B frames inherit the anchor base (frame_qp adds the type
 * cascade) and I frames read the track without polluting it with intra-domain
 * magnitudes.
 * ABR/VBV/2-pass still use the self-calibrating zero-motion frame_complexity. */
#define CRF_BASE_CPLX  140.0    /* per-MB ME-compensated cost that sits at qp=crf */
#define CRF_QP_SLOPE   1.8      /* QP per log2 of complexity (a 0.6 qcomp would be 2.4) */
#define CRF_QP_CAP     1.5      /* max QP discount below crf for easy content */
#define CRF_MBT_LEVEL      2.3  /* QP added to --crf under mb-tree (fitted, rc_set_qp_crf) */
#define CRF_MBT_FPS_SLOPE  2.9  /* QP per doubling of the frame rate from 30 fps (fitted) */

/* The ABR error-correction gain. */
#define RCP_GAIN 0.1

/* Proportional overshoot charge for in-flight VBV entries: the virtual
 * buffer charges r_hi * vpred per pending frame, and the burst gate falls
 * back to serial when even that bound approaches the constraint. Corpus
 * measurement (12 runs, ~3k frames): the bits/vpred distribution has p50
 * ~0.8-0.9 and p90 ~1.8-2.3, but an UNBOUNDED tail (near-zero predictions,
 * regime shifts) -- so r_hi covers the proportional body only, and the tail
 * is carried by the extrapolation guards + the shock multiplier + the
 * content-jump gate (see below), which the compliance battery validates. */
#define VBV_RHI 2.0
/* a buffer under this many frames of maxrate, or under two bursts, is too
 * short for capped VBR bursts to ride predictions (rcp_vbv_gate) */
#define VBV_SHORT 8.0

/* Extrapolation guards. QPD: how far below the model's
 * calibrated QP regime a PIPELINED B decide may go (the serial schedule has
 * no floor -- its per-frame actuals catch a dive within one frame; a flying
 * burst decides bframes+1 QPs blind, and the bits model under-predicts ~2x
 * per 6 QP of downward extrapolation on static content). CJUMP: complexity
 * ratio past the calibrated content regime at which the burst gate goes
 * tight (the missed-cut / fade-end shape: the scale is calibrated on the old
 * regime and no multiplier covers the jump). CLIMB: how far a frame has to
 * pass the one that last started a warm-up to start it over: out of black the
 * picture keeps changing, and a scale measured a burst ago is already short. */
#define VBV_QPD   6
#define VBV_CJUMP 4.0
#define VBV_CLIMB 1.25
/* capped CRF: a new picture, by its lowres inter cost over its intra cost */
#define VBV_NEW   0.95
/* capped CRF: an anchor planned this many QP under the last is measured. a
 * settled plan moves less than that */
#define VBV_SEG_DROP 2.0
/* A burst decided with frames in flight: the predictions' margin, and the most
 * bits x qscale per complexity that content codes, whatever was predicted */
#define VBV_LAG_RHI 4.0
#define VBV_LAG_KMAX 2.0

static double rc_tunable(const char *n, double def)
{
    const char *s = y264_env(n);
    return s ? atof(s) : def;
}
/* the integer form, for an on/off knob: atoi, so "0x1" reads 0 and a
 * value atof would make inf or nan can't reach an int conversion */
static int rc_int_tunable(const char *n, int def)
{
    const char *s = y264_env(n);
    return s ? atoi(s) : def;
}

/* Every rate-control calibration constant the decides read. Resolved once
 * at open: decides run on the stair driver thread and nothing on a decide
 * path calls getenv. */
void rc_knobs_resolve(yah264_encoder_t *e)
{
    struct rc_knobs *k = &e->rck;
    /* The one-pass ABR model ("The RF2 model" above). Every value below is
 * a sweep read on the band ladders (ten clips, 120 frames, --threads 1)
 * against the build before this model: rate tracking from the ABR ladder
 * plus capped VBR (maxrate 1.5x, buffer 2x the target, whole clip), quality
 * from the ABR band's BD-VMAF-NEG. A value is the one that improved both, or
 * the one with no clip above the old model where only one moved.
 *   ovc_gain 16 / ovc_gain_up 12: QP per window of error, under- and
 *     overspend. Symmetric gains 3..16 traded tracking (better with gain)
 *     against the overspend side reacting to every I frame's cost; 16 down
 *     with 12 up beat the old model's tracking on both ladders and its BD.
 *   ovc_gain_cbr 10 / ovc_gain_cbr_up 4: CBR's window is a quarter of the
 *     buffer, so the ABR gains saturate the feedback on every I frame and
 *     the QP swings +-6 (16/12 lost up to 23% BD on the CBR band). Read on
 *     CBR tracking (maxrate = bufsize = target), the CBR band and sintel's
 *     CBR underflow count: 4..16 symmetric and 6..16 / 2..12 asymmetric.
 *     Re-read once CBR stopped running every burst serially (the dive rule
 *     in rcp_vbv_gate): 14/4 overspent samsung by 5.6%, and 8..14 under,
 *     4..8 over gave 10/4 as the pair that tracks tighter than the old
 *     model (median 0.52% vs 0.58%, worst -2.5% vs -3.95%) with every
 *     scorable clip of the CBR band ahead.
 *   rfm_degen 4: a frame whose decide complexity per MB is below this stays
 *     out of the ledger (its bits still count in the feedback's error).
 *     A near-black opening otherwise credits the ledger with frames that
 *     cost nothing, and the ledger then reads several QP low for the rest
 *     of a short encode: sintel at CBR 352 kbit/s coded its B frames at
 *     QP 51 behind cheap anchors. The value is the per-frame model's own
 *     degenerate-frame line, 4; with it sintel reads
 *     -26 / -13 / -18% BD at ABR / VBR / CBR and no other band clip moves.
 *   ovc_win 2, ovc_t0 2 s: window 1 tracks tighter but costs akiyo; 3 drifts.
 *     t0 0.5, 1, 2, 3: 2 was best on akiyo and samsung.
 *   ovc_lo / ovc_hi 6 QP: 3..9 inert (the feedback rarely saturates).
 *   rfm_slew 0.25 (x qp_step): 0.125..2 on the band; at 1 and above akiyo
 *     and samsung read above the old model, 0.25 and below none.
 *   itrk_decay 0.9: 0 (no track) costs samsung 1.5%; 0.85..0.98 read
 *     within 0.2% of each other on the band, so the CBR cells decided:
 *     sintel's four CBR rungs underflow 25 / 15 / 18 / 17 times at 0.85 /
 *     0.9 / 0.95 / 0.98 (the build before this model: 16).
 *   open_ia/ib/ic: least squares of the settled P base QP on log2 intra
 *     cost per MB and log2 target bits per MB, 88 ABR encodes of 22
 *     non-band clips (CIF to 1080p, four rates each), rms 4.8 QP.
 *   open_imargin 8: RF2's opening when the lowres fit fell under its floor.
 *     Swept 0 / 4.8 / 8 on a 150-frame 2160p window of an open animated
 *     title at 2 and 5 Mbit/s: 8 is the only value both closer to the
 *     target and higher in PSNR-Y than the old opening at both rates. With
 *     no window for the lowres fit (rf2_window) the intra fit
 *     opens unmodified: margins -3..4.8 there each cost some band clip more.
 *   With no window for the lowres fit (rf2_window) the opening
 *   comes from the intra fit, which cannot see motion, and two corrections
 *   act over the first rfm_fb_t (2) seconds:
 *   open_tex_t 6500 / open_tex_g 10 / open_tex_m 6: the opening I goes
 *     g x log2(t / intra cost per MB) QP under the fit's level, at most m.
 *     Flat, low-texture content keeps a good I as a reference for long
 *     (touchdown, akiyo, samsung, foreman read 2..12% better with it);
 *     textured, moving content does not (bus, park_joy and ducks lose 1..4%
 *     with any flat offset). g 6 / 8 / 10, m 6 / 8: 10 / 6 is the only pair
 *     with every band clip ahead of the old opening at no lookahead;
 *   rfm_open_iw 0.5: the opening I's weight in an unshared ledger after a
 *     lowres-fit opening. 0 (out) put 24-frame clips on target but let the
 *     first two seconds of screen content, noise and 4K live action run
 *     12-46 points over; 0.35 / 0.5 / 0.7 / 1 (the unweighted I) were read on 15 cells
 *     of both kinds, mean |rate error| 13.1 / 12.5 / 12.6 / 22.5%. it
 *     rises to whole as the I's cost goes from 10 to 16 frames of target
 *     (steps at 8-14, 10-16, 11-12 and 12-20 read on 28 cells: 10-16 put
 *     every overshoot case within 5 points of the unweighted I and kept the short-clip
 *     wins but 3 points of bbb 720p's), and is whole on unpredictable
 *     content.
 *   rfm_slew_fb 1 / rfm_slew_fb_up 0.35 (x qp_step): the ledger's slew while
 *     the opening is unproven, the first rfm_fb_t seconds of an instance
 *     that opened cold (under CBR, only of one that opened on the intra
 *     fit, where it falls a full step even with frames in flight). a
 *     falling ledger is the fit having opened too high
 *     and may follow at a full step. after an intra-fit opening a rising one
 *     is mostly the opening I's own spike, so it rises at 0.35, and not
 *     faster than the normal slew after an I lowered on purpose. Symmetric
 *     0.5 / 1 / 2 and rising 0.25 / 0.35 / 0.4 / 0.5 / 0.75 were read; 0.35
 *     is the only rising value with every clip ahead. after a lowres-fit
 *     opening on an unshared ledger half of the I is out of it, so a rising
 *     ledger is the fit having opened low (grain), and it follows at
 *     the full step too: the fixed slew left 24-frame clips 20-50% under
 *     target. a shared ledger holds every GOP's I and rises at 0.35 (the
 *     full step there cost sunflower 1080p 4% BD-VMAF v1 at six threads).
 *   open_ioff, open_ip0: see the per-frame opening in rcp_decide.
 *   open_rfs: see the per-frame opening in rcp_decide.
 *   pf_slew 1, blur_decay 0.5: the per-frame rf model (--abr-model rf);
 *     slew 1 and 2 inert, blur 0.3 and 0.75 each left a clip above the old
 *     model, 0.5 none.
 * vbv_seg_frac 0.75: where a parallel capped-CRF GOP brings the buffer back to
 *   (vbv_seg_wants). 0.5 left one of static content too little for its key.
 * The fill controller (vbv_fill_budget), which a VBV pass 2 steers by:
 * vbv_fill_frac 0.5, vbv_fill_hup 1 (the surplus is released at once),
 * vbv_fill_h 2 and vbv_fill_min 0.5, read on the compliance cells
 * (scripts/cvbr_compliance.sh). */
    k->rfm_slew       = 0.25;
    k->rfm_slew_fb    = 1.0;
    k->rfm_fb_t       = 2.0;
    k->rfm_slew_fb_up = 0.35;
    k->rfm_open_iw    = 0.5;
    k->rfm_degen      = 4.0;
    k->pf_slew        = 1.0;
    k->ovc_gain       = 16.0;
    k->ovc_gain_up    = 12.0;
    k->ovc_gain_cbr   = 10.0;
    k->ovc_gain_cbr_up = 4.0;
    k->ovc_lo         = 6.0;
    k->ovc_hi         = 6.0;
    k->ovc_win        = 2.0;
    k->ovc_t0         = 2.0;
    k->itrk_decay     = 0.9;
    k->blur_decay     = 0.5;
    k->open_ia        = 31.7;
    k->open_ib        = 1.41;
    k->open_ic        = -4.14;
    k->open_ioff      = 4.0;
    k->open_imargin   = 8.0;
    k->open_tex_t     = 6500.0;
    k->open_tex_g     = 10.0;
    k->open_tex_m     = 6.0;
    k->open_ip0       = 28.0;
    k->open_rfs       = 30.0;
    k->vbv_fill_frac  = 0.5;
    k->vbv_seg_frac   = 0.75;
    k->vbv_fill_h     = 2.0;
    k->vbv_fill_hup   = 1.0;
    k->vbv_fill_min   = 0.5;
    k->abr_pbf        = 1.3;
    k->abr_vbvov_grow = 6.0;
    k->abr_vbvov_pow  = 1.0;
    k->abr_vbvov_vbr  = 0.75;
    k->rf2_seed_a     = 24.63;
    k->rf2_seed_b     = 2.419;
    k->rf2_seed_c     = -4.116;
    k->rf2_iseed_a    = 8.692;
    k->rf2_iseed_b    = 2.924;
    k->rf2_iseed_c    = -1.315;
    k->vbv_plan_h     = 32.0;
    k->vbv_plan_t     = 0.5;
    /* A segment of a parallel split assumes the handoff occupancy, half the
 * buffer, where a sequential encode measures a buffer that is usually full
 * there (median 1.00 at the joins of 7-10 minute titles at the 1.5x cap).
 * Held at the 0.5 target, that segment's opening burst read as a deficit and
 * coded its first P and B frames at about 0.6 of their sequential size,
 * every GOP; the exit corridor and the fit test still bound it. The target
 * there follows the highest occupancy the segment has reached, half a buffer
 * below it, and this is its floor. 0.25 vs 0 on 7-10 minute titles: 0
 * underflowed, 0.25 did not. */
    k->vbv_plan_tj    = 0.25;
    k->vbv_plan       = rc_int_tunable("Y264_VBV_PLAN", 1);
    k->vbv_posti      = (int)rc_tunable("Y264_VBV_POSTI", 1.0);
    k->vbv_low        = rc_tunable("Y264_VBV_LOW", 0.25);
    k->vbv_cbr_dive   = 2.0;
    k->vbv_posti_raise = 3.0;
    k->vbv_posti_n    = 2.0;
    k->crf_base       = CRF_BASE_CPLX;
    k->crf_slope      = CRF_QP_SLOPE;
    k->crf_cap        = CRF_QP_CAP;
    k->crf_level      = rc_tunable("Y264_CRF_LEVEL", CRF_MBT_LEVEL);
    k->crf_fps_slope  = CRF_MBT_FPS_SLOPE;
}

/* The AQ frame-mean (DC) term on the CRF base QP (2026-09-05, the across-shot
 * allocation term). The absolute-anchor AQ offset is strength x (log2 energy
 * - anchor); its per-MB part (the within-frame gradient) was calibrated at
 * strength 0.4 on single-shot clips, where its frame mean is a per-clip
 * constant the band cannot see. Across shots that mean IS the allocation:
 * the reference encoder's output moves ~4 QP between the shots of a
 * concatenation (read from the bitstream) where we moved ~1.5, which turned a 6-14% per-clip lead
 * into a 5-13% deficit on multi-shot sequences. This adds the missing part,
 * (dcstr - acstr) x (frame mean - anchor), to the ANCHOR's base QP; B frames
 * inherit it through frame_qp's anchor base + cascade, so the P/B relation
 * is untouched and every base-keyed consumer (lookahead lambda, cascade,
 * psy, trellis) sees it -- the offset form of the same term lost 2.4% on
 * mobile for exactly that reason. Gate: ms_cif_30 / ms_720p_50 /
 * ms_1080p_25 -8.2 / -4.1 / -6.2% BD-VMAF-NEG vs flat (BD gap to the reference
 * encoder +13.4 / +4.9 / +7.3 -> +4.4 / +0.3 / +0.7); the 12-clip band at matched rate
 * median +0.30 / mean -0.26 / worst +0.94, sintel -5.73. dcstr (Y264_AQ_DC)
 * is the frame-level strength, swept 0.94-1.14 in steps of 0.02 on the CRF
 * band and the deep band at matched rate (median and worst clip, CRF; deep):
 *   0.94  -0.18 +0.43; -0.91 +1.49     1.06  -0.40 +0.19; -0.80 +1.26
 *   0.96  -0.55 +0.73; -0.96 +1.02     1.08  -0.38 +0.42; -0.98 +2.06
 *   0.98  -0.55 +0.73; -0.99 +1.82     1.10  -0.45 +0.42; -0.66 +0.93
 *   1.00  -0.50 +0.61; -0.72 +1.76     1.12  -0.50 +0.44; -0.50 +1.29
 *   1.02  -0.35 +0.41; -0.94 +0.60     1.14  -0.41 +0.68; -0.76 +1.61
 *   1.04  -0.47 +0.31; -0.94 +0.46
 * Those medians are flat from 0.96 to 1.12, but the window stops short of
 * where long multi-shot titles respond. A wider sweep (12-clip CRF band and
 * 10-clip deep band at matched rate, against the pre-redesign build; median
 * and worst clip, CRF; deep):
 *   1.04  -0.52 +0.35; -1.23 +0.02     1.4   -0.34 +1.01; -0.69 +2.04
 *   1.2   -0.58 +1.14; -1.10 +0.41     1.6   -0.08 +0.58; -0.78 -0.31
 *   1.3   -0.41 +0.15; -0.91 +1.18
 * and on long multi-shot titles (BD-VMAF-NEG vs the reference CLI): a 1080p
 * animated feature -1.81 at 1.04, -4.08 at 1.2, -5.60 at 1.4 over the full
 * ladder, the same on matched-quality windows; its 2160p cut -0.24 / -0.67 /
 * -1.93 at 1.04 / 1.2 / 1.3; the multi-shot set gains 3.2-3.5% at 1.2. 1.3
 * has the lowest worst clip on the CRF band and recovers the long titles;
 * 1.4 starts to cost the static deep-band clip. So 1.3 under uncapped CRF;
 * capped CRF and a bitrate target keep 1.04 (encoder open). acstr is the
 * field's own strength, aq-strength times the mode-2 gain. Non-reference B
 * frames get their frame-level term from aq_analyze's centre pull instead. */
/* The frame DC as a RATE-EQUIVALENT shift instead of the plain log-energy
 * mean, at weight w = AQ_DC_RQW. Applied per macroblock, the
 * absolute offset of a near-flat MB costs almost nothing, while the plain mean
 * moves every MB of the frame by it; a frame that is mostly flat (dark scenes, credits on black, 4K
 * animation) takes a base QP several points lower than the offset field's rate
 * justifies. Each MB is weighted by a rate proxy 2^(w*l) + 1 and
 * the DC is the base shift that spends what the per-MB strength-1.0 field
 * would. Measured 2026-09-27 at w 0.25: multi-shot -0.92 / -3.16 / -0.38%, CRF
 * band median -0.20% (9 of 12, worst foreman +0.65%), chimera and meridian
 * 2160p and BBB 2160p windows neutral at matched size. w 0.5 overshoots
 * (multi-shot +1.15 / -1.85 / +1.73%). */
#define AQ_DC_RQW 0.25
static double crf_frame_dc(yah264_encoder_t *e, pixel *const src[3])
{
    if (!e->aq_abs || !src || !src[0]) return 0.0;
    int wmb = e->width_in_mbs, hmb = e->height_in_mbs, n = wmb * hmb;
    int stride = e->pstride[0];
    double *lv = malloc((size_t)n * sizeof(double));
    if (!lv) return 0.0;
    /* The frame gain comes from the coded field's metric, log2(var + afloor)
 * as in mbtree_invqscale. Under CRF the DC reads the same metric, since it
 * sets the base QP the field sits on. Under ABR the DC is an input to the
 * rate model instead, and there it reads log2(var + dcfloor) with a far lower
 * floor, so a black or near-black frame reads as one: with the field's floor
 * a black-leader cell (sintel_720p, 450-648 kbps) ran 4-17 points further
 * over its target than the baseline, and with dcfloor 1/256 it runs 1-10
 * points under it. Under CRF that floor costs akiyo and stefan 0.3-2%
 * (three ladder shifts each), so CRF keeps the field's. */
    /* capped VBR takes the CRF AQ constants and the field's floor with them:
 * on dcfloor bbb-x10_2160p lost about a point of BD-VMAF v1, and the VBV
 * cap already bounds the black-frame overshoot the low floor was for */
    double dfl = e->aq_rabr ? e->aq_dcfloor : y264_aq_afloor();
    double sum = 0, sum2 = 0;
    long key = (long)e->cur_disp + 1;
    y264_mbsums_t *ms = mbsums_at(e, key);
    const uint32_t *held = y264_mbsums_hold(ms, key);
    for (int mby = 0; mby < hmb; mby++)
        for (int mbx = 0; mbx < wmb; mbx++) {
            const pixel *s = src[0] + (mby * 16) * stride + mbx * 16;
            uint32_t v2[2];
            if (held) memcpy(v2, held + 2 * (mby * wmb + mbx), sizeof v2);
            else      y264_dsp.var16x16(s, stride, v2);
            double mean = v2[0] / 256.0, var = v2[1] / 256.0 - mean * mean;
            if (var < 0) var = 0;
            double l = y264_aq_l(var, dfl);
            lv[mby * wmb + mbx] = l;
            double lg = y264_aq_l(var, y264_aq_afloor());
            sum += lg; sum2 += lg * lg;
        }
    if (held) pthread_mutex_unlock(&ms->mx);
    double fmean = sum / n, fsd2 = sum2 / n - fmean * fmean;
    double astr = (double)e->aq_strength * y264_aq_gain(fmean, fsd2 > 0 ? sqrt(fsd2) : 0, 0, e->aq_rabr);
    double rqw = AQ_DC_RQW, num = 0, den = 0, lsum = 0;
    for (int i = 0; i < n; i++) lsum += lv[i];
    for (int i = 0; i < n; i++) {
        double c = pow(2.0, rqw * lv[i]) + 1.0, d = lv[i] - e->aq_anchor;
        num += c * pow(2.0, -e->aq_dcstr * d / 6.0);
        den += c * pow(2.0, -astr * d / 6.0);
    }
    free(lv);
    if (den > 0.0)
        return -6.0 * log2(num / den);
    return (e->aq_dcstr - astr) * (lsum / n - e->aq_anchor);
}

static void rc_set_qp_crf(yah264_encoder_t *e, double C, int type)
{
    if (type == 2)
        return;                                 /* B: anchor base + cascade */
    if (type == 1) {
        e->crf_cblur = e->crf_cblur_init ? 0.6 * e->crf_cblur + 0.4 * C : C;
        e->crf_cblur_init = 1;
    }
    double qp;
    if (!e->crf_cblur_init) {
        qp = e->crf;                            /* leading I: no P track yet */
    } else if (e->crf_on && e->mbtree_rate) {
        /* Under mb-tree the per-MB field carries each frame's importance, and
 * the frame-level content term is the AQ DC (crf_dc), so the base is flat.
 * A term on the blurred lowres cost against the clip's own running
 * geometric mean was read at matched rate on six clips: +0.6 / +1.2 QP per
 * log2 cost sintel_720p 10% / 21% (its scene cuts read as complexity), -0.6
 * buys sintel 4.9% and costs akiyo 1.6%. Neither sign is same-or-better on
 * every clip. */
        qp = e->crf;
    } else {
        double base_permb = e->rck.crf_base;
        double slope = e->rck.crf_slope;
        double base = base_permb * e->width_in_mbs * e->height_in_mbs;
        double adj = slope * log2(e->crf_cblur / base);
        /* Asymmetric: complex content takes the full upward adjustment, but the
 * easy-content discount is capped -- yah264 already overspends flat
 * content at qp=crf (coding overhead), so letting it drop further is
 * pure VMAF-saturated waste. */
        double cap = e->rck.crf_cap;
        if (adj < -cap) adj = -cap;
        qp = e->crf + adj;
    }
    /* The CRF operating point under mb-tree. mb-tree's offsets are mean
 * negative (they lend QP to the referenced blocks), so at a flat base the
 * encode would spend well above what --crf N spends in the reference
 * encoder's output. A level and a frame-rate slope put it back, both
 * fitted from outside measurement: our bytes against the reference CLI's
 * bytes at the same --crf (--preset medium, 120 frames, 22 clips at 24 to
 * 60 fps, CRF 20/24/28/32, 88 cells). A least-squares fit of the per-cell QP
 * gap on log2(fps / 30) proposed level 2.3 and slope 2.6; encoding the grid
 * around it (2.2/2.6, 2.3/2.9, 2.4/2.6, 2.5/3.3) picked 2.3/2.9 at a median
 * |bytes ratio - 1| of 5.2% (worst cell 27.7%). The slope is there because
 * that encoder's output at equal --crf codes higher-rate material at a
 * higher QP. The form is a constant rather than a function of qcomp because
 * the CRF path runs at a fixed qcomp. Y264_CRF_LEVEL overrides the level. */
    if (e->crf_on && e->mbtree_rate) {
        double fps = (e->param.timebase.fps_num > 0 && e->param.timebase.fps_den > 0)
                   ? (double)e->param.timebase.fps_num / e->param.timebase.fps_den : 30.0;
        if (fps < 1.0) fps = 1.0;
        if (fps > 240.0) fps = 240.0;
        qp += e->rck.crf_level + e->rck.crf_fps_slope * log2(fps / 30.0);
    }
    qp += e->crf_dc;                            /* the frame DC (crf_frame_dc), 0 otherwise */
    if (qp < 1) qp = 1;
    if (qp > 51) qp = 51;
    e->qp = (int)lround(qp);
    /* The base the RATE FACTOR chose, kept before the buffer gets to raise it.
 * --crf-max bounds the raise and not the mapping, so the bound needs both
 * numbers to tell them apart. */
    e->crf_pre_qp = e->qp;
    e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
}

/* The bits a frame may spend without a rate feedback or a segment plan (a VBV
 * pass 2, constant QP): a proportional controller that steers the occupancy
 * toward a target fill.
 *
 *   goal    = vbv_fill_frac x size
 *   allowed = rate + (fill - goal) / H, at least vbv_fill_min x rate
 *   H       = vbv_fill_hup above the goal, vbv_fill_h below it
 *
 * One frame's arrival plus 1/H of the distance to the goal: above it the
 * surplus is released (all of it, at hup 1), below it each frame gives back
 * 1/H of the deficit, and the floor keeps a deep deficit from starving a run
 * of frames outright (the buffer then climbs at (1 - min) x rate per frame).
 * It gives a key no more than any other frame, so CRF plans over the segment
 * instead (vbv_seg_wants), and capped VBR over the burst (vbv_burst_plan_qp). */
static double vbv_fill_budget(const yah264_encoder_t *e, double fill)
{
    double goal = e->rck.vbv_fill_frac * e->vbv.size;
    /* a pass-2 GOP the splitter planned steers to the level it leaves at,
     * where that is under half, and the last one to nothing where it plans
     * none: held at half, a GOP that joined low climbed back instead of
     * spending. one encoder for the clip keeps half, except as below */
    if (e->tp_pass >= 2 && e->tp_exit > 0.0 && e->vbv_seg_h < goal)
        goal = e->vbv_seg_h;
    else if (e->tp_pass >= 2 && e->tp_exit <= 0.0 && e->tp_join > 0.0)
        goal = 0.0;
    /* ...and with a cap at or under its target, to half the next key, or
     * half the buffer where that is less: the cap refills only what the plan
     * spends, so a reserve of half the buffer is never spent, but keys that
     * nearly fill the buffer need one. the key is this encoder's plan's where
     * it codes it, else the splitter's #key. an encoder the exit corridor
     * holds to its end level over all its frames steers to nothing: the
     * corridor keeps the keys their buffer, and a goal on top starves it */
    if (e->tp_pass >= 2 && e->param.rc.vbv_maxrate <= e->param.rc.bitrate) {
        int i = e->tp_idx > 0 ? e->tp_idx - 1 : 0;
        double nk = e->tp_nkey && i < e->tp_n ? e->tp_nkey[i] : e->tp_key;
        if (e->tp_hold_end)
            goal = 0.0;
        else if (nk > 0.0 && 0.5 * nk < goal)
            goal = 0.5 * nk;
    }
    double h = fill > goal ? e->rck.vbv_fill_hup : e->rck.vbv_fill_h;
    if (h <= 0) h = 1.0;
    double allowed = e->vbv.rate + (fill - goal) / h;
    double lo = e->rck.vbv_fill_min * e->vbv.rate;
    return allowed > lo ? allowed : lo;
}

/* capped CRF, which prices its spend ahead (vbv_seg_wants) */
int vbv_seg_on(const yah264_encoder_t *e)
{
    return e->vbv_on && e->crf_on && !e->abr_on && !e->tp_pass;
}

/* the share of its refill a picture leaves the buffer: under capped CRF, what's
 * left when the coming ones cost four times the recent average at QP 51, as
 * after a cut near the end */
#define SEG_EXIT_COST 4.0
static double vbv_exit_keep(const yah264_encoder_t *e)
{
    if (!vbv_seg_on(e) || e->vseg.den <= 0.0)
        return e->vbv_exit_k;
    double least = e->vseg.num / e->vseg.den / pow(2.0, (51 - 12) / 6.0);
    return fmin(e->vbv_exit_k, fmax(1.0 - SEG_EXIT_COST * least / e->vbv.rate, 0.0));
}

/* what the buffer must hold once `pictures` more are coded for the rest of the
 * segment to bring it back to the handoff level */
static double vbv_exit_need(const yah264_encoder_t *e, int pictures)
{
    int rem = e->vbv_exit_n - e->vbv_ndec - pictures;
    return e->vbv_seg_h - (rem > 0 ? rem : 0) * vbv_exit_keep(e) * e->vbv.rate;
}

/* The bits ceiling for one frame at a given occupancy: the fit test, the fill
 * budget where it applies, a pass 2's reserve and the exit corridor. One
 * function so the serial clamp, the pipelined clamp and the first-frame
 * re-encode bound cannot drift apart. */
static double vbv_limit(const yah264_encoder_t *e, double fill, int budget)
{
    /* Fit test: don't drain it dry. `fill` is the occupancy the frame is
 * removed FROM -- the buffer law credits a frame's refill after its
 * removal (fill += rate - bits), so the refill of the frame's own interval
 * is already in it -- and the frame has to fit in what is there. This read
 * 0.9 * (fill + rate) until 2026-10-03, one frame of refill more than the
 * buffer holds at the removal, which let the model sit at "empty" while the
 * stream underflowed by up to a frame's worth of the cap. */
    double limit = 0.9 * fill;
    /* Never zero: every caller reads "limit <= 0" as "no limit", and an empty
 * buffer is the case that wants the HIGHEST QP, not none. */
    if (limit < 0.01 * e->vbv.rate) limit = 0.01 * e->vbv.rate;
    if (!e->abr_on && budget && !vbv_seg_on(e)) {
        double b = vbv_fill_budget(e, fill);
        if (b < limit) limit = b;
    }
    /* pass 2: never more than the buffer holds, whatever the fill estimate
     * reads (fade CIF at 350/350/35 coded a 35.2 kbit frame) */
    if (e->tp_pass >= 2 && limit > 0.9 * e->vbv.size)
        limit = 0.9 * e->vbv.size;
    if (e->tp_resv_cur > 0.0) {
        /* pass 2: leave the next frame what it needs at QP 51, out of what
         * the buffer holds by the frames' real sizes: at their predictions'
         * margin an anchor still in the ledger left its B frames nothing */
        double x = fill + e->tp_fill_gap + e->vbv.rate - e->tp_resv_cur;
        if (x < 0.02 * e->vbv.rate) x = 0.02 * e->vbv.rate;
        if (x < limit) limit = x;
    }
    if (e->vbv_exit_n > 0) {
        /* The exit corridor (yah264_encoder_vbv_handoff): leave enough in the
 * buffer that the frames still to come, each keeping vbv_exit_keep of its
 * refill, bring it back to the handoff level by the last frame. Wide open
 * for most of a segment, it narrows over the final stretch and requires
 * the level itself of the last frame. */
        double need = vbv_exit_need(e, 0);
        /* a pass 2 knows what its remaining frames give back at QP 51: it
         * leaves what they can't make up, and no more. charged only for its
         * last frames, a GOP that drained in its body starved its tail at QP
         * 50-51 (f10 CIF at 600/600/600 k30, three threads), or could not
         * reach the level at all and the next GOP's key underflowed */
        if (e->tp_pass >= 2 && e->tp_slack)
            need = e->vbv_seg_h - e->tp_slack_cur;
        double x = fill + e->tp_fill_gap + e->vbv.rate - need;
        if (x < 0.02 * e->vbv.rate) x = 0.02 * e->vbv.rate;
        if (x < limit) limit = x;
    }
    return limit;
}

static double vbv_fit_limit(const yah264_encoder_t *e, double fill)
{
    return vbv_limit(e, fill, 0);
}

/* the measured-size bound's ceiling: a pass 2 answers there to the fit test,
 * the corridor and its reserve, not the half-full budget, which re-coded
 * frames that never underflowed */
double vbv_bound_limit(const yah264_encoder_t *e, double fill)
{
    return vbv_limit(e, fill, e->tp_pass < 2);
}

/* --crf-max: the ceiling on what the VBV may raise a frame to. `base` is the
 * QP the rate control had already chosen and `raised` the one the buffer wants;
 * the answer is the raise, bounded, and never below the base -- a frame the
 * rate factor already put above the ceiling keeps the QP it was given, because
 * this bounds the raise and not the mapping.
 *
 * The bound is read on the CODED QP, after the frame-type cascade and any
 * zone offset, for the same reason --qpmax is: a bound on the base QP is not a
 * bound a viewer can see. `off` is the coded QP minus the base at entry, which
 * is what turns one into the other.
 *
 * The buffer is then allowed to under-run, and that is the option, not a
 * defect: the caller asked for the quality floor and the model is what pays.
 * scripts/vbv_check.py reports the under-run. */
double crf_max_clip(const yah264_encoder_t *e, double base, double raised, int off)
{
    if (e->crf_max <= 0.0 || raised <= base)
        return raised;
    double ceil_base = e->crf_max - off;
    if (ceil_base < base) ceil_base = base;
    return raised > ceil_base ? ceil_base : raised;
}





/* The serial rate-control head, for every frame that does not ride rcp: the
 * base QP of the frame about to be coded, from the previous frames' actuals
 * (pure CRF or CQP at the defaults; ABR, 2-pass and VBV only with the pipeline
 * off). CRF reads the ME-compensated lowres cost; ABR, VBV and 2-pass keep
 * the full-resolution zero-motion metric their bits models calibrate on. The
 * replayed values are consumed in a fixed order: C, Ccrf, then the frame DC. */
void rc_head_serial(yah264_encoder_t *e, int type, int is_ref, pixel *const src[3])
{
    (void)is_ref;
    ctl_rc_land(e);
    if (!e->crf_on) return;             /* CQP: the base QP is fixed */
    double C = 0.0;
    if (rc_cplx_wanted(e)) { C = RCR_VAL(e->rcr, RCR_FC, frame_complexity(e, src, type == 0)); e->rc_cplx = C; }
    double Ccrf = RCR_VAL(e->rcr, RCR_FCME, frame_complexity_me(e));
    if (type != 2) e->crf_dc = RCR_VAL(e->rcr, RCR_CRFDC, crf_frame_dc(e, src));
    rc_set_qp_crf(e, Ccrf, type);
}

/* The CRF head of a frame decided outside emit_frame (a buffered B, a
 * staircase anchor): the same calls in the same order as rc_head_serial's
 * CRF branch, so rc_cplx and the replay stream match the
 * serial path. A B frame's decide is a no-op (it inherits the anchor base);
 * want_c = 0 skips the full-resolution probe where it would race (async). */
void rc_head_crf(yah264_encoder_t *e, int type, pixel *const src[3], int want_c)
{
    ctl_rc_land(e);
    double C = 0.0;
    if (want_c && rc_cplx_wanted(e)) { C = RCR_VAL(e->rcr, RCR_FC, frame_complexity(e, src, 0)); e->rc_cplx = C; }
    double Ccrf = RCR_VAL(e->rcr, RCR_FCME, frame_complexity_me(e));
    if (type != 2) e->crf_dc = RCR_VAL(e->rcr, RCR_CRFDC, crf_frame_dc(e, src));
    rc_set_qp_crf(e, Ccrf, type);
}


/* Warm phase: the first RCP_WARM decides run with SERIAL-TIGHT feedback (the
 * pipeline stays disengaged and pops are immediate), so the per-type models
 * calibrate in the rcp complexity domain before any lag begins. Keyed on the
 * DECIDE COUNT -- pure config/sequence state, identical at every thread
 * count. Warm-up was the whole measured accuracy gap: a seed error decides an
 * entire mini-GOP under lag, and the CLI's per-GOP encoders restart the
 * transient every keyint. */

int rcp_warm(const yah264_encoder_t *e)
{
    return (int)atomic_load_explicit(&e->rcp_seq, memory_order_relaxed) < RCP_WARM;
}

/* Per-type VBV bits model in the rcp decide-complexity domain, falling back
 * across types until calibrated (abr_scale_for's shape). 0.0 = nothing
 * calibrated yet: predictions unavailable, the clip stays off and the burst
 * gate stays tight. */
static double rcp_vbv_scale_for(const yah264_encoder_t *e, int type)
{
    return rcbm_k(&e->bm_rvbv, type, 0.0);
}

/* Effective prediction scale: max(per-type, shared). The shared scale is the
 * serial model's shape -- one EMA across every coded frame -- and exists for
 * regime shocks: a huge mispredicted anchor snaps it up, so the B decides
 * that follow predict big and the clip fires (the per-type B scale, trained
 * on the OLD regime, would stay blind for a whole burst). Over-prediction
 * only binds near the constraint, where conservative is correct. */
static double rcp_vbv_scale_eff(const yah264_encoder_t *e, int type)
{
    double vs = rcp_vbv_scale_for(e, type);
    if (e->bm_rvbvs.have[0] && e->bm_rvbvs.k[0] > vs)
        vs = e->bm_rvbvs.k[0];
    return vs;
}

/* 1 when a picture is many times as complex as what the type's scale was
 * measured on */
static int rcp_vbv_jump(const yah264_encoder_t *e, int type, double C)
{
    return e->bm_rvbv.have[type] && C > VBV_CJUMP * e->bm_rvbv.cplx[type];
}

/* 1 when a picture has outgrown the one that last started a warm-up */
static int rcp_vbv_climb(const yah264_encoder_t *e, double C)
{
    return e->rcp_vbv_peak > 0 && C > VBV_CLIMB * e->rcp_vbv_peak;
}

/* after a jump the scales are relearned, so bursts stay serial. pass 2 measures
 * every frame as it is, and nothing holds pass 1 to the buffer */
static int rcp_vbv_rewarm(const yah264_encoder_t *e)
{
    return !e->tp_pass && atomic_load_explicit(&e->rcp_seq, memory_order_relaxed) < e->rcp_vbv_warm_to;
}

/* After a step of more than 3x. The retarget moves the operating point by
 * 6 log2(1/r), the move that is right when a frame's bits go as 1/qscale. On
 * real content they fall faster with the QP: foreman and bbb spend a tenth of
 * the bits about 9 QP up, not 20, so a 10x step down landed some 10 QP too
 * coarse, a step up as far too fine, and the ledger took seconds to walk
 * back. So a large step lands at 6 log2(1/r) / RT_FIT_K0, and then the
 * content's own slope is read off the frames: a run of groups coded before
 * the step and the first run coded at the new QP give k (bits go as
 * qscale^-k), and the ledger, its references and its in-flight predictor
 * shift so that run's spend would have hit the new target. A second run,
 * nearer the target, refits once more. A group is an anchor and the B frames
 * decided after it, the two fields of a frame together, so a group never
 * mixes the levels of two pyramids; a run is as few whole groups as hold a
 * quarter second and the gap to the move. I frames are left out of the
 * means, and a scene cut in or between the runs stops the refit. Coded bits
 * and QPs only, each frame's own (rcp_fill), so a replay refits the same
 * way. */
#define RT_HIST 256
#define RT_OWN_MAX 64
/* the least a measured run spans, in seconds: a quarter second already
 * spans two groups at 30 fps; half a second read worse on every clip */
#define RT_FIT_RUN 0.25
#define RT_FIT_SKIP_MAX 40
#define RT_FIT_KMIN 1.0
#define RT_FIT_KMAX 3.0
/* the slope a landing assumes before any frame at the new rate is coded;
 * the clips measured read 1.15 to 2.3 across a 10x step */
#define RT_FIT_K0 1.5
/* refits: the second, from the group after the first, reads the slope
 * nearer the target */
#define RT_FIT_STAGES 2
/* after the last refit the ledger runs on a short memory for a while: its
 * work and owed decay with a time constant of RT_FAST_T seconds for
 * RT_FAST_LEN seconds, so frames at the new rate outweigh the history coded
 * at the old one within about a second. what the decay takes out of owed
 * still counts toward the ledger's age (rfm_drop), so the feedback window is
 * unchanged */
#define RT_FAST_T   1.0
#define RT_FAST_LEN 2.0

static void rc_fast_start(yah264_encoder_t *e)
{
    e->rt_fast = (int)lround(RT_FAST_LEN * rfm_pic_rate(e));
}

static void rc_fast_step(yah264_encoder_t *e)
{
    double d = exp(-1.0 / (RT_FAST_T * rfm_pic_rate(e)));
    e->rfm_drop += (1.0 - d) * e->rfm_owed;
    e->rfm_work *= d;
    e->rfm_owed *= d;
    e->rfm_rec_lost *= d;   /* a later restore adds it back to the decayed work */
    e->rt_fast--;
}

/* the next decide is the first at the moved QP. a frame's bits can reach
 * the ledger as many entries from its own as there are frames in flight, so
 * the group measured after a move stands that far, and at least a group,
 * from it (and the group before the step as far before it) */
static void rc_fit_mark(yah264_encoder_t *e, unsigned first)
{
    int g = e->param.bframes + 1 > 16 ? 16 : e->param.bframes + 1;
    if (e->fields) g *= 2;              /* decisions count fields */
    e->rt_fit_seq = first;
    e->rt_fit_skip = e->rcp_n > g ? (e->rcp_n > RT_FIT_SKIP_MAX ? RT_FIT_SKIP_MAX : e->rcp_n) : g;
    e->rt_fit_bset = 0;
    e->rt_fit_b1set = 0;
}

/* the ledger and its references only: a refit runs inside an anchor's rate
 * decision, which sets the base QP from them right after, and B frames code
 * on their own anchor's base. (moving the base when a refit could land
 * mid-burst put the rest of the burst on a different base from its anchor,
 * and ran bbb's 10x step up 62% over) */
static void rc_fit_shift(yah264_encoder_t *e, double shift)
{
    double f = pow(2.0, shift / 6.0);
    e->rfm_work *= f;
    e->rfm_rec_work *= f;
    e->rfm_rec_lost *= f;
    for (int t = 0; t < 3; t++) {
        e->bm_rf2kc.k[t] *= f;
        if (e->slew_set[t]) e->slew_ref[t] += shift;
    }
    e->itrk_qp += shift * e->itrk_wt;
    for (int j = 0; j < e->last_ref_n; j++)
        e->last_ref_qp[j] += shift;
    e->abr_qp += shift;
    if (e->abr_qp < 1) e->abr_qp = 1;
    if (e->abr_qp > 51) e->abr_qp = 51;
}

/* the frames of decide sequence [lo, hi) in the history: the mean bits and
 * frame QP (the rate control's QP for the frame, before the adaptive-
 * quantization and mb-tree offsets inside it) of those that aren't intra, and whether a scene cut is among them.
 * 0 when one has left the history or every one is intra */
static int rc_fit_span(const yah264_encoder_t *e, unsigned lo, unsigned hi,
                       double *bits, double *qp, int *cut, int pins)
{
    double b = 0.0, q = 0.0;
    int n = 0, seen = 0, pinned = 0;
    int have = e->rt_hn < RT_HIST ? e->rt_hn : RT_HIST;
    *cut = 0;
    for (int i = 0; i < have; i++) {
        if ((int)(e->rt_hist[i].seq - lo) < 0 || (int)(e->rt_hist[i].seq - hi) >= 0) continue;
        seen++;
        *cut |= e->rt_hist[i].cut;
        if (e->rt_hist[i].intra) continue;
        b += e->rt_hist[i].bits;
        q += e->rt_hist[i].fqp;
        pinned += e->rt_hist[i].pin;
        n++;
    }
    if (seen != (int)(hi - lo) || n == 0) return 0;
    /* a run held at a QP bound says nothing about the content's slope: its
     * bits answer the clamp, and a refit read off it moves without limit */
    if (pins && 2 * pinned > n) return 0;
    *bits = b / n;
    *qp = q / n;
    return 1;
}

/* every frame of decide sequence [lo, hi) has been counted into the history */
static int rc_fit_counted(const yah264_encoder_t *e, unsigned lo, unsigned hi)
{
    unsigned have = e->rt_hn < RT_HIST ? e->rt_hn : RT_HIST, seen = 0;
    for (unsigned i = 0; i < have; i++)
        if ((int)(e->rt_hist[i].seq - lo) >= 0 && (int)(e->rt_hist[i].seq - hi) < 0)
            seen++;
    return seen == hi - lo;
}

/* the frames each measured point spans: whole groups, at least the gap s
 * and a quarter second, so one short group's noise can't set the slope */
static unsigned rc_fit_frames(const yah264_encoder_t *e)
{
    long q = lround(RT_FIT_RUN * rfm_pic_rate(e));
    unsigned n = (unsigned)e->rt_fit_skip;
    return q > (long)n ? (unsigned)q : n;
}

/* refitting is over, by its last stage or a stop: the short memory runs */
static void rc_fit_end(yah264_encoder_t *e)
{
    e->rt_fit = 0;
    rc_fast_start(e);
}

/* the last whole group (an anchor and the frames decided after it, up to the
 * next anchor) that ends at or before decide sequence lim: its first and end
 * sequence. 0 when the history doesn't hold one */
/* a frame that starts a group: an anchor, or an anchor frame's first field */
static int rc_fit_starts(const yah264_encoder_t *e, int i)
{
    return e->rt_hist[i].type != 2 && !e->rt_hist[i].f2;
}

/* whole consecutive groups whose last frame is decided at or before lim,
 * as few as hold at least n frames: their first and end sequence. 0 when
 * the history doesn't hold them */
static int rc_fit_groups_before(const yah264_encoder_t *e, unsigned lim, unsigned n,
                                unsigned *lo, unsigned *hi)
{
    int have = e->rt_hn < RT_HIST ? (int)e->rt_hn : RT_HIST, f2 = 0, f1 = 0;
    unsigned a2 = 0, a1 = 0;
    for (int i = 0; i < have; i++)
        if (rc_fit_starts(e, i) && (int)(e->rt_hist[i].seq - (lim + 1u)) <= 0
            && (!f2 || (int)(e->rt_hist[i].seq - a2) > 0)) {
            a2 = e->rt_hist[i].seq;
            f2 = 1;
        }
    if (!f2) return 0;
    for (int i = 0; i < have; i++)
        if (rc_fit_starts(e, i) && (int)(e->rt_hist[i].seq - (a2 - n)) <= 0
            && (!f1 || (int)(e->rt_hist[i].seq - a1) > 0)) {
            a1 = e->rt_hist[i].seq;
            f1 = 1;
        }
    if (!f1) return 0;
    *lo = a1;
    *hi = a2;
    return 1;
}

/* runs at each anchor's rate decision, after the frames whose bits are in
 * have been committed, with cur the decision's own sequence number. Group B
 * is the first group whose anchor is decided rt_fit_skip or more frames
 * after the move; it ends at the next anchor (cur, when that anchor is
 * decided), and the refit lands at the first anchor decision at which every
 * frame of B has been counted: this one at one thread, a later one when the
 * pipeline still holds some. A group with a scene cut in it, or a cut
 * between the two groups, stops the refit, as a missing group does, and the
 * moves made stand */
static void rc_fit_step(yah264_encoder_t *e, unsigned cur)
{
    unsigned n = rc_fit_frames(e);
    if (!e->rt_fit_bset) {
        if ((int)(cur - (e->rt_fit_seq + (unsigned)e->rt_fit_skip)) >= 0) {
            e->rt_fit_b0 = cur;
            e->rt_fit_bset = 1;
        }
        return;
    }
    if (!e->rt_fit_b1set) {
        if ((int)(cur - (e->rt_fit_b0 + n)) < 0)
            return;                     /* B holds fewer than n frames yet */
        e->rt_fit_b1 = cur;
        e->rt_fit_b1set = 1;
    }
    unsigned b0 = e->rt_fit_b0, b1 = e->rt_fit_b1, lo = e->rt_fit_lo, ahi;
    double qa = e->rt_fit_qa, ba = e->rt_fit_ba, qb, bb, qx, bx;
    int cut = 0, cx = 0;
    if (!rc_fit_counted(e, b0, b1))
        return;                         /* B's bits aren't all in yet */
    if (e->rt_fit == 1) {
        if (!rc_fit_groups_before(e, e->rt_fit_seq - (unsigned)e->rt_fit_skip, n, &lo, &ahi)
            || !rc_fit_span(e, lo, ahi, &ba, &qa, &cut, 1)) {
            rc_fit_end(e);
            return;
        }
    }
    if (!rc_fit_span(e, b0, b1, &bb, &qb, &cx, 1) || !(ba > 0.0) || !(bb > 0.0)
        || !rc_fit_span(e, lo, b1, &bx, &qx, &cut, 0) || cut) {
        rc_fit_end(e);
        return;
    }
    /* the slope between the two newest points. a few QP apart, frame-to-frame
     * noise would swamp it; outside [1, 3] the content changed between the
     * two points more than the QP did (sintel's unflagged changes read 0.95
     * and drove the largest moves when clamped to the edge). either way the
     * last slope stands */
    double k = e->rt_fit_k;
    if (fabs(qb - qa) >= 3.0) {
        double f = -6.0 * log2(bb / ba) / (qb - qa);
        if (isfinite(f) && f >= RT_FIT_KMIN && f <= RT_FIT_KMAX)
            k = f;
    }
    rc_fit_shift(e, 6.0 / k * log2(bb / e->abr_target_bpf));
    e->rt_fit_k = k;
    e->rt_fit_qa = qb;
    e->rt_fit_ba = bb;
    e->rt_fit_lo = b0;
    if (e->rt_fit++ >= RT_FIT_STAGES)
        rc_fit_end(e);
    else
        rc_fit_mark(e, cur);
}

/* a picture's share of a key's cost before one is coded, where no lookahead
 * says. low: a key the buffer can carry is coded at its CRF QP */
#define SEG_PRIOR_BLIND 0.02
#define SEG_PRIOR_MIN 0.003     /* headers and skips */
#define SEG_PRIOR_MAX 1.0       /* a black key says nothing about what follows it */
static double vbv_seg_prior(const yah264_encoder_t *e, double key)
{
    double r = e->vseg.ratio;
    return key * (r < 0.0 ? SEG_PRIOR_BLIND : fmin(fmax(r, SEG_PRIOR_MIN), SEG_PRIOR_MAX));
}

/* Content that got cheaper: the averages would hold its QP up for seconds. A GOP
 * that hands its buffer on keeps them, since it can't win back a wrong guess. */
#define SEG_EASED 0.25          /* of the recent cost */
#define SEG_LEVEL 0.5           /* of the buffer: where run rests, and under it nothing is forgotten */
static int vbv_seg_forgets(const yah264_encoder_t *e, double fill)
{
    return !e->vbv_exit_n && fill >= SEG_LEVEL * e->vbv.size;
}

/* two P frames in a row far under the ones before leave the averages little
 * weight */
static void vbv_seg_note_p(yah264_encoder_t *e, double c)
{
    struct vbv_seg *g = &e->vseg;
    if (g->p > 0.0 && c < SEG_EASED * g->p) {
        if (++g->easy >= 2 && vbv_seg_forgets(e, e->vbv.fill)) {
            g->num *= SEG_EASED; g->den *= SEG_EASED;
            g->run_num *= SEG_EASED; g->run_den *= SEG_EASED;
            g->p = c;
        }
        return;
    }
    g->easy = 0;
    g->p = g->p > 0.0 ? 0.7 * g->p + 0.3 * c : c;
}

/* a key that costs c starts the averages over where the lookahead says the
 * pictures after it are cheap */
static void vbv_seg_note_key(yah264_encoder_t *e, double c, double fill)
{
    struct vbv_seg *g = &e->vseg;
    double est = vbv_seg_prior(e, c);
    if (g->ratio >= 0.0 && est > 0.0 && g->den > 0.0 && est < SEG_EASED * g->num / g->den
        && vbv_seg_forgets(e, fill)) {
        g->num = g->run_num = est;
        g->den = g->run_den = 1.0;
        g->p = 0.0;
    }
}

/* a coded picture's cost, for the plans after it */
#define SEG_DECAY 0.95      /* a picture: the last twenty or so count */
#define SEG_RUN 2.0         /* buffer lengths the longer average spans */
static void vbv_seg_note(yah264_encoder_t *e, const struct rcp_pend *p)
{
    struct vbv_seg *g = &e->vseg;
    int base = p->fqp - p->casc;        /* a zone or a forced QP moves it off base_qp */
    double c = (p->bits + p->framing) * pow(2.0, (base - 12) / 6.0);
    if (p->rc_type == 0) {
        g->key = p->f2 ? g->key + c : c;
        if (p->icost > 0.0)
            g->key_w = g->key / p->icost;
        g->floor = p->base_qp > p->crf_qp ? fmin(p->base_qp, base) : 0;
        if (g->den <= 0.0 && !p->f2) {
            g->num = g->run_num = vbv_seg_prior(e, c);
            g->den = g->run_den = 1.0;
        }
        return;
    }
    if (p->type == 1)
        vbv_seg_note_p(e, c);
    double run = fmax(1.0 - e->vbv.rate / (SEG_RUN * e->vbv.size), SEG_DECAY);
    g->num = SEG_DECAY * g->num + c;
    g->den = SEG_DECAY * g->den + 1.0;
    g->run_num = run * g->run_num + c;
    g->run_den = run * g->run_den + 1.0;
}

/* Commit one popped entry's actuals into the committed ledger. */
static void rcp_account(yah264_encoder_t *e, const struct rcp_pend *p)
{
    if (!p->own_filled) {
        /* the slot took an earlier-coded frame's bits; this frame's own come
         * later, and are paired with what it was decided as */
        if (e->rt_own_n == RT_OWN_MAX)
            e->rt_own[0] = e->rt_own[--e->rt_own_n];
        struct rt_own *o = &e->rt_own[e->rt_own_n++];
        o->disp = p->disp; o->seq = p->seq; o->type = p->type; o->f2 = p->f2;
        o->cut = p->cut; o->intra = p->rc_type == 0; o->fqp = p->fqp; o->rs = p->rs;
        o->pred = p->pred; o->pin = p->pin;
    }
    if (e->abr_rf2) {
        if (e->rt_fast > 0)
            rc_fast_step(e);
    }
    if (e->vbv_on) {
        double qscale = pow(2.0, (p->fqp - 12) / 6.0);
        /* First measurement per type SNAPS (see the abr note below). The QP
 * and complexity regime EMAs travel with the scale: they define where
 * the model is trustworthy (the extrapolation guards). The scale is a
 * ratio of decayed SUMS, bits*qscale over complexity, so each frame weighs
 * in by its complexity. An average of per-frame ratios lets a run of
 * near-empty frames -- a black stretch codes ~400 bits of headers at any
 * complexity -- set the scale, and after the cut the first real frame
 * moves it by 0.3 of the way: chimera's post-cut P predicted 252 kbit at
 * the QP its predecessor had just coded 747 kbit at. Weighted, the empty
 * frames carry almost no weight and the first real frame takes the scale. */
        double qs_bits = p->bits * qscale, cx = p->vcplx > 0 ? p->vcplx : 1.0;
        int jump = rcp_vbv_jump(e, p->type, p->vcplx);
        if (jump || rcp_vbv_climb(e, p->vcplx)) {
            e->rcp_vbv_warm_to = p->seq + RCP_WARM;
            e->rcp_vbv_peak = p->vcplx;
        }
        {
            struct rc_bmodel *m = &e->bm_rvbv, *sh = &e->bm_rvbvs;
            int t = p->type, w = m->have[t], ws = sh->have[0];
            m->num[t]   = rcbm_sum(w, m->num[t], qs_bits);
            m->den[t]   = rcbm_sum(w, m->den[t], cx);
            sh->num[0]  = rcbm_sum(ws, sh->num[0], qs_bits);
            sh->den[0]  = rcbm_sum(ws, sh->den[0], cx);
            m->k[t]    = m->num[t] / m->den[t];
            m->qp[t]   = rcbm_ema(w, m->qp[t], p->fqp);
            m->cplx[t] = rcbm_ema(w, m->cplx[t], p->vcplx);
            m->have[t] = 1;
            sh->k[0]   = sh->num[0] / sh->den[0];
            sh->have[0] = 1;
        }
        /* Shock: decaying max of the accounted overshoot ratio. Capped (one
 * pathological ratio must not sterilise the encoder for long). Past a jump the
 * ratio says how far off the old scale was, and the scale has moved. */
        if (p->vpred > 0) {
            double r = jump ? 1.0 : p->bits / p->vpred;
            if (r > 16.0) r = 16.0;
            double sh = 0.7 * e->rcp_vbv_shock;
            e->rcp_vbv_shock = r > sh ? r : sh;

            if (e->rcp_vbv_shock < 1.0) e->rcp_vbv_shock = 1.0;
        }
        /* The buffer law, actuals only. */
        {
            int empty = 0;
            /* The buffer is charged what crosses the wire: the payload and
 * its framing (p->framing, the same charge the two-pass ledger takes).
 * The payload alone undercounts by about 60 bits a picture, and the error
 * only resets when the buffer runs full: after a few hundred pictures of
 * drain the model read 30 kbit of occupancy the stream did not have
 * (sintel, CBR). */
            /* a pass 2 also walks a decoder's buffer as vbv_check does, which
             * starts over from empty after an underflow where the model
             * carries the deficit, to count the pictures that underflowed */
            if (e->tp_pass >= 2) {
                if (!e->tp_shadow_on) {
                    e->tp_shadow = e->vbv.fill;
                    e->tp_shadow_on = 1;
                }
                double f = e->tp_shadow + e->vbv.rate;
                if (f > e->vbv.size) f = e->vbv.size;
                f -= p->bits + p->framing + p->emu;
                if (f < 0.0) { e->tp_unfit++; f = 0.0; }
                e->tp_shadow = f;
            }
            e->vbv.fill = rcbuf_step(&e->vbv, e->vbv.fill,
                                     p->bits + p->framing + (vbv_seg_on(e) ? p->emu : 0.0), &empty);
            if (vbv_seg_on(e))
                vbv_seg_note(e, p);
            if (e->vbv_joined && e->vbv.fill > e->vbv_jpk) e->vbv_jpk = e->vbv.fill;
        }
    }
    if (e->abr_on) {
        double qscale = pow(2.0, (p->fqp - 12) / 6.0);
        double s = p->bits * qscale / p->rceq;
        if (e->abr_rf || e->abr_rf2) {
            /* The per-frame model divides a B by pb_factor so a B's
 * cheapness cannot drag its whole rate factor down; under mb-tree the
 * P/B ratio is 1. The ledger never decays: with a VBV the feedback's
 * window is tied to the buffer instead (abr_vbvov_frac). RF2 credits
 * a frame at its accounting base QP (the frame-level QP before the
 * per-MB offsets, DC removed), which keeps "bits at base q"
 * self-consistent with frames coded at base + offset; its rceq is 1. */
            double pb = p->type == 2 && !e->abr_rf2 ? e->rck.abr_pbf : 1.0;
            double accqp = e->abr_rf2 ? p->acc_qp : p->fqp;
            double qacc = e->abr_rf2 ? pow(2.0, (accqp - 12) / 6.0) : qscale;
            double contrib = p->bits * qacc / (p->rceq * pb);
            if (e->abr_rf2 && p->cplx > 0) {
                double k = contrib / p->cplx;
                e->bm_rf2kc.k[p->type] = rcbm_ema(e->bm_rf2kc.have[p->type], e->bm_rf2kc.k[p->type], k);
                e->bm_rf2kc.have[p->type] = 1;
            }
            int skip = 0;
            if (e->abr_rf2 && e->rck.rfm_degen > 0) {
                double nmb = (double)(e->width_in_mbs * e->height_in_mbs);
                skip = nmb > 0 && p->cplx / nmb < e->rck.rfm_degen;
            }
            /* a young ledger would read the opening I's one-off bits as every
 * frame's cost, so a cheap one counts at part weight; one that cost many
 * frames' target was opened low and must be repaid (rfm_open_iw) */
            if (e->rf2_open_key && p->type == 0) {
                double w = e->rck.rfm_open_iw;
                double r = (p->bits / e->abr_target_bpf - 10.0) / 6.0;
                if (r > 0) w += (1.0 - w) * (r < 1 ? r : 1);
                if (rf2_unpredictable(e)) w = 1.0;
                contrib *= w;
                e->rf2_open_key = 0;
            }
            if (!skip && e->abr_rf2) {
                double d = exp(-1.0 / rfm_pic_rate(e));
                e->rfm_rec_work = e->rfm_rec_work * d + contrib;
                e->rfm_rec_owed = e->rfm_rec_owed * d + e->abr_target_bpf;
            }
            if (!skip) {
                e->rfm_work += contrib;
                e->rfm_owed += e->abr_target_bpf;
            }
            /* a degenerate opening i owes nothing, so the miss is read from
             * where the ledger stands once the opening frame is counted,
             * both fields of it under field coding */
            if (e->abr_rf2 && e->rfm_open_owed < 0.0 && --e->rfm_open_left <= 0) {
                e->rfm_open_work = e->rfm_work;
                e->rfm_open_owed = e->rfm_owed;
            }
            if (e->rc_shared && e->abr_rf2)
                rc_shared_add(e, skip ? 0.0 : contrib, skip ? 0.0 : e->abr_target_bpf, p->bits, e->abr_target_bpf);
            rfm_note_coded(e, p->fqp - p->dcq, p->type);
        }
        /* First measurement per type SNAPS over the open-time seed (a guess);
 * later ones EMA. The burst lag decides a whole mini-GOP on the seed,
 * so letting it drag through the EMA doubled the warm-up overshoot. */
        e->bm_abr.k[p->type] = rcbm_ema(e->bm_abr.meas[p->type], e->bm_abr.k[p->type], s);
        /* The calibrated QP regime per type, for the lag guard in rcp_decide.
 * Travels with the scale for the same reason the VBV one does: it is
 * the statement of where this model has actually been measured. */
        e->bm_abr.qp[p->type] = rcbm_ema(e->bm_abr.meas[p->type], e->bm_abr.qp[p->type], p->fqp);
        e->bm_abr.meas[p->type] = 1;
        e->bm_abr.have[p->type] = 1;
        e->abr_cum_actual += p->bits;
        e->abr_cum_target += e->abr_target_bpf;
    }
    if (e->tp_fp) {        /* pass 1 and pass 3 both record */
        fprintf(e->tp_fp, "%d %.0f %.0f %d %d\n", p->rc_type, p->cplx, p->bits,
                p->fqp, p->is_ref ? 1 : 0);
        e->tp_nrec++;
    }
    if (e->tp_pass >= 2) {
        e->tp_rem_target -= p->bits;
        e->tp_rem_cq -= p->cq;
        e->tp_actual += p->bits;
        e->tp_framing += p->framing;
        e->tp_nacc++;
        /* p->pred is this frame's MODELLED bits at the QP it was actually
 * coded at, so the ratio of these two sums is the plan model's
 * systematic bias -- which is what the correction's second term
 * divides out. Only planned frames contribute to both. */
        if (p->tp_rec >= 0) {
            e->tp_ebsum += p->pred;
            /* The bias is read only on frames pass 1 coded at 4 bits a
 * macroblock or more. Below that a frame is nearly all skip
 * (sintel's black opening codes ~200 bits at 3600 MBs), its bits
 * are framing and headers that do not scale with the quantiser,
 * and they read k ~0.22 there, which dropped the fade after it a
 * full 6 QP. Swept 0.5 / 1 / 2 / 4 / 8 bits a MB: 4 read the best
 * BD and the lowest worst rate error over the band (sintel -8.8%,
 * akiyo -0.55%; 8 put touchdown +0.9% and akiyo's error to 2.4%). */
            int mbs = e->width_in_mbs * e->height_in_mbs;
            /* a frame the --nal-hrd hold raised codes where the plan's
             * 1/qscale model does not reach (blocks turning to skip), and
             * its ratio would hold the plan's QPs high long after */
            if (!p->held && e->tp_stats[p->tp_rec].bits >= TP_LOBITS * mbs) {
                e->tp_kact += p->bits;
                e->tp_kmod += p->pred;
            }
            else if (!p->held && tp_floor_content(e, p->tp_rec)) {
                e->tp_lact += p->bits;
                e->tp_lmod += p->pred;
                e->tp_lcnt++;
                e->tp_lact3[e->tp_stats[p->tp_rec].type] += p->bits;
                e->tp_lmod3[e->tp_stats[p->tp_rec].type] += p->pred;
            }
            else if (!p->held && tp_unfloored_content(e, p->tp_rec)) {
                e->tp_uact += p->bits;
                e->tp_umod += p->pred;
                e->tp_ucnt++;
            }
        }
    }
}

/* The pop BOUND: entries decided before this seq may account. The newest non-B
 * decide is the shipped rule and is exactly one burst of lag; Y264_RCP_LAG n
 * holds n bursts back instead, by naming the anchor n decides ago.
 *
 * This is where the lag has to live. DEFERRING THE DRAIN ALONE IS WRONG: it
 * makes the anchor decide lagged at t8 and zero-lag at t1, because the serial
 * path has nothing in flight, so every entry is filled and the commit loop in
 * rcp_decide takes them all. A lag that is a function of what happens to be
 * finished is not a schedule; the bound has to be a coding-order fact, and a
 * decide sequence number is one.
 *
 * Bits ARE allowed to move with the thread count -- e->rcp_lag is 0 at a width
 * that cannot engage, deliberately -- but only as a function of STATIC
 * configuration resolved at open. A drain-only version reads which chains have
 * finished, which would make the ledger depend on scheduling at a fixed thread
 * count, and run-to-run determinism is not negotiable. */
static unsigned rcp_pop_bound(const yah264_encoder_t *e)
{
    int n = e->rcp_lag;
    if (n == 0) return e->rcp_anchor_seq;        /* shipped rule */
    /* The bound has to leave pending exactly the bursts the drain leaves in
 * flight -- and that is a claim about every decide in the burst, not just
 * the anchor's. Keeping burst n-1 live means burst n's own B decides see it
 * unaccounted too, so popping it at the anchor (which the newest-anchor
 * bound does) would make the serial path account a burst the pipelined path
 * still has flying. One step further back per burst kept: hist[0] is the
 * PREVIOUS anchor, so "seq < hist[n-1]" retires everything older than the
 * n bursts the ring is holding. */
    int i = n - 1;
    if (i > Y264_STAIR_K - 1) i = Y264_STAIR_K - 1;
    return e->rcp_anchor_hist[i];
}

/* Retire the oldest ledger entry: account it unless it was dropped, then pop
 * it. Every commit goes through here (the pop bound, the anchor prologues,
 * the burst gate, flush). */
static void rcp_retire_head(yah264_encoder_t *e)
{
    struct rcp_pend *p = &e->rcp[e->rcp_head];
    if (!p->dropped)
        rcp_account(e, p);
    e->rcp_head = (e->rcp_head + 1) % RCP_MAX;
    e->rcp_n--;
}

/* Retire every entry that has its bits, oldest first, regardless of the pop
 * bound: an ABR or zero-lag anchor, the burst gate and flush. */
static void rcp_commit_filled(yah264_encoder_t *e)
{
    while (e->rcp_n > 0 && e->rcp[e->rcp_head].filled)
        rcp_retire_head(e);
}

/* Pop every filled entry decided BEFORE the pop bound, oldest first. Pops
 * land between the anchor's decision and the next decide on every path (serial,
 * W2, stair sync/async), so decides always see the same ledger + pending mix.
 * An ABR anchor pops past the bound, in rcp_decide. */
static void rcp_pop_ready(yah264_encoder_t *e)
{
    unsigned bound = rcp_pop_bound(e);
    while (e->rcp_n > 0) {
        struct rcp_pend *p = &e->rcp[e->rcp_head];
        if (!p->filled ||
            ((int)(bound - p->seq) <= 0 &&
             p->seq > (unsigned)RCP_WARM && !p->tight))
            break;          /* warm-phase and tight-burst entries pop on fill */
        rcp_retire_head(e);
    }
}

/* Actual coded bits arrive (coding order == push order). */
/* the own record of input frame disp, the earliest decided first: one whose
 * ledger slot was already committed (rt_own), else its entry in the queue,
 * which is marked coded. 0 when neither holds it */
static int rc_own_find(yah264_encoder_t *e, int disp, struct rt_own *o)
{
    int best = -1;
    for (int i = 0; i < e->rt_own_n; i++)
        if (e->rt_own[i].disp == disp
            && (best < 0 || (int)(e->rt_own[i].seq - e->rt_own[best].seq) < 0))
            best = i;
    if (best >= 0) {
        *o = e->rt_own[best];
        e->rt_own[best] = e->rt_own[--e->rt_own_n];
        return 1;
    }
    for (int i = 0; i < e->rcp_n; i++) {
        struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
        if (!p->own_filled && p->disp == disp) {
            p->own_filled = 1;
            o->disp = p->disp; o->seq = p->seq; o->type = p->type; o->f2 = p->f2;
            o->cut = p->cut; o->intra = p->rc_type == 0; o->fqp = p->fqp; o->rs = p->rs;
            o->pred = p->pred; o->pin = p->pin;
            return 1;
        }
    }
    return 0;
}

/* frame disp is done with no bits: forget its own record */
static void rc_own_take(yah264_encoder_t *e, int disp)
{
    struct rt_own o;
    rc_own_find(e, disp, &o);
}

void rcp_fill(yah264_encoder_t *e, double bits, int disp)
{
    for (int i = 0; i < e->rcp_n; i++) {
        struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
        if (!p->filled) {
            p->filled = 1; p->bits = bits;
            p->framing = 8.0 * (e->nal_framing - e->nal_framing_seen);
            e->nal_framing_seen = e->nal_framing;
            p->emu = 8.0 * (e->nal_emu - e->nal_emu_seen);
            e->nal_emu_seen = e->nal_emu;
            break;
        }
    }
    /* the ledger takes the bits in the order they come, which above one
     * thread isn't the order the frames were decided in (an anchor can be
     * coded before the B frames decided ahead of it). what belongs to the
     * frame itself, the live-control rate scale and the large-step history,
     * goes to the frame's own record */
    struct rt_own o;
    if (rc_own_find(e, disp, &o)) {
        if (e->abr_on) {
            if (o.rs != 1.0)
                e->abr_cum_actual += (o.rs - 1.0) * bits;
            e->rt_shadow += o.rs * bits;
        }
        if (e->abr_rf2) {
            int i = (int)(e->rt_hn++ % RT_HIST);
            e->rt_hist[i].seq = o.seq;
            e->rt_hist[i].disp = o.disp;
            e->rt_hist[i].type = o.type;
            e->rt_hist[i].f2 = o.f2;
            e->rt_hist[i].fqp = (int16_t)o.fqp;
            e->rt_hist[i].bits = bits;
            e->rt_hist[i].cut = o.cut;
            e->rt_hist[i].intra = o.intra;
            e->rt_hist[i].pin = o.pin;
        }
    } else if (e->abr_on) {
        e->rt_shadow += bits;       /* no record: counted at its arrival slot */
    }
    rcp_pop_ready(e);
}

/* Re-price the newest un-filled ledger entry after the first-frame bound moved
 * the QP out from under it. rcp_decide wrote the entry with the QP the model
 * chose; the re-encode ships a different QP, and if the entry keeps the old one
 * then the virtual buffer advances on a frame that was never coded and the
 * accounting calibrates the bits model against the wrong quantiser.
 *
 * This is the half of the retry the write-up warned would be easy to miss: the
 * NAL and the ledger both have to see it. Deterministic -- it reads only the
 * decided QP and the entry, never timing or thread count. */
void rcp_reqp(yah264_encoder_t *e, int type, int is_ref)
{
    if (e->rcp_n <= 0)
        return;
    struct rcp_pend *p = &e->rcp[(e->rcp_head + e->rcp_n - 1) % RCP_MAX];
    if (p->filled)
        return;                             /* already accounted; not ours */
    int nf = frame_qp(e, type, is_ref);
    double r = pow(2.0, (double)(p->fqp - nf) / 6.0);   /* bits track 1/qscale */
    p->acc_qp += e->qp - p->base_qp;    /* the rate factor credits the QP coded */
    /* a pass-2 frame the buffer raised is no longer the plan's: keep it out
     * of the model bias */
    if (e->tp_pass >= 2)
        p->held = 1;
    p->base_qp = e->qp;
    p->fqp = nf;
    p->pred *= r;
    p->vpred *= r;
}

/* CAVLC-overflow drop: remove without accounting (mirrors the serial skip). */
void rcp_drop(yah264_encoder_t *e, int disp)
{
    if (e->tp_fp)
        e->tp_drop = 1;                     /* its record is never written */
    /* the dropped frame's own slot when it's still open, else the first open
     * one, as a fill would take. today a drop only happens on the serial
     * emit, where they're the same slot; marking the frame's own keeps a
     * drop from shifting the slots of frames coded out of order */
    struct rcp_pend *d = NULL;
    for (int i = 0; i < e->rcp_n; i++) {
        struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
        if (p->filled) continue;
        if (!d) d = p;
        if (p->disp == disp) { d = p; break; }
    }
    if (d) { d->filled = 1; d->dropped = 1; d->bits = 0; }
    /* the dropped frame itself comes to nothing: no bits will follow it */
    rc_own_take(e, disp);
    rcp_pop_ready(e);
}

/* Flush/close: commit everything that has bits. The caller's flush points are
 * part of the API call sequence, identical at every thread count. */
void rcp_flush_all(yah264_encoder_t *e)
{
    rcp_commit_filled(e);
}

/* The VIRTUAL buffer: the committed fill (actuals only) plus a conservative
 * advance for each in-flight entry -- rate in, r_hi * vpred out, clamped at the
 * rim per step exactly like the serial law. Pure function of (ledger, pending)
 * state, so it is identical on every path and thread count.
 *
 * drop_tail is how many of the newest entries to leave out. rcp_vbv_clip runs
 * before its own entry is pushed and passes 0; the measured-size bound runs
 * after and passes 1, so neither charges the frame against itself. */
static double vbv_vfill(const yah264_encoder_t *e, int drop_tail, int meas, double rhi, double kmin)
{
    double fill = e->vbv.fill;
    int n = e->rcp_n - drop_tail;
    for (int i = 0; i < n; i++) {
        const struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
        if (meas && p->dropped)
            continue;
        double b = meas && p->filled ? p->bits + p->framing + (vbv_seg_on(e) ? p->emu : 0.0)
                 : fmax(rhi * p->vpred, kmin * p->vcplx / pow(2.0, (p->fqp - 12) / 6.0));
        fill = rcbuf_step(&e->vbv, fill, b, NULL);
    }
    return fill;
}

double rcp_vbv_vfill(const yah264_encoder_t *e, int drop_tail)
{
    return vbv_vfill(e, drop_tail, 0, VBV_RHI, 0.0);
}

/* the occupancy the measured-size bound reads: frames already coded count at
 * their real size. B frames wait for the next anchor to pop, and at the
 * predictions a B the buffer couldn't hold got past */
double rcp_vbv_vfill_bound(const yah264_encoder_t *e, int drop_tail)
{
    return vbv_vfill(e, drop_tail, 1, VBV_RHI, 0.0);
}

/* Capped VBR: plan the whole burst at the anchor (Y264_VBV_PLAN, default on).
 *
 * The per-frame fit test only fires when the buffer is nearly empty, and under
 * a bitrate target nothing else holds it up. On a cheap opening the rate
 * factor banks a surplus and codes low; when the hard section arrives the
 * buffer drains from full to the floor inside a second, and the encode then
 * runs pinned there, every frame clipped against 0.9 of a near-empty buffer --
 * a QP sawtooth of +-4 within each mini-GOP (sollevante 1080p at 12.5 Mbit/s
 * spent 400 frames at 5% occupancy). The B frames inherit the anchor's base, so
 * the anchor is where the burst's spend is decided, and this prices all of it:
 * the anchor plus every buffered B, each at the model's prediction, walked
 * through the buffer law. The base is the lowest QP at or above the rate
 * factor's whose walk keeps every frame inside 0.9 of what it is removed from
 * and ends the burst on a trajectory toward the target level -- half the
 * buffer -- closing the gap over rck.vbv_plan_h frames rather than at once.
 * Above the target the burst may spend down to it, so a full buffer is spent
 * on hard content exactly as before; below it the raise arrives one burst at a
 * time instead of as a wall.
 *
 * Capped VBR only: under CBR the buffer has no headroom to plan around and the
 * spend-the-spare branch owns the top. A pure function of the ledger, the
 * pending B complexities and the decided QP, so it moves with nothing else. */
static int vbv_plan_on(const yah264_encoder_t *e)
{
    return e->rck.vbv_plan && e->abr_on && e->vbv_on && !e->vbv_cbr && !e->tp_pass;
}

static double vbv_burst_plan_qp(const yah264_encoder_t *e, double C, int type, int is_ref,
                                double fill)
{
    /* The plan is a trajectory, not the underflow guard, so it prices
 * the burst at each type's own measured scale: no shared-scale maximum
 * and no shock multiplier. Those two are the fit test's margin, and they
 * stay there (rcp_vbv_clip). In the plan they priced the P after every
 * intra frame at three to four times what it coded, and the plan answered
 * with a base 10 to 20 QP above the rate factor's for the next few
 * anchors: on a 10-minute 720p title, one spike per cut. */
    /* ...and only at scales this instance has measured. A GOP instance
 * opens with none, and the cross-type fallback priced the P after its
 * first I at the I frame's scale: a one-anchor spike of 10 to 20 QP at
 * every GOP start. That P is priced from the I it follows instead, scaled
 * by how much of its intra cost the lookahead's search left: near 1 for a
 * frame that is all new (a flash, a second cut), where the I's scale is
 * the right price and the raise is wanted, and well under 1 for the
 * ordinary P of a held shot. Its B frames take the same price until one is
 * measured. Any other unmeasured case is left to the fit test. */
    double va, vb = rcp_vbv_scale_eff(e, 2);
    int have_a = e->bm_rvbv.have[type], have_b = e->bm_rvbv.have[2];
    if (!have_a) {
        if (type != 1 || !e->bm_rvbv.have[0] || e->rcp_cur_cvi <= 0.0)
            return 0.0;
        double r = e->rcp_cur_cme / e->rcp_cur_cvi;
        va = e->bm_rvbv.k[0] * (r < 1.0 ? r : 1.0);
    } else
        va = rcp_vbv_scale_for(e, type);
    if (have_b)
        vb = rcp_vbv_scale_for(e, 2);
    else if (!have_a)
        vb = va;
    else if (e->nbuf > 0)
        return 0.0;
    if (va <= 0.0)
        return 0.0;
    if (vb <= 0.0) vb = va;
    double H = e->rck.vbv_plan_h;
    /* A joined segment keeps the low target only until it has seen its
 * buffer: the target follows the highest occupancy the model has reached,
 * half a buffer below it, up to the sequential target. Held low for the
 * whole segment, it drained the buffer long after the opening and cost the
 * frames there on titles whose buffer was full at the join; stepped up
 * after a fixed count of frames, it forced a climb where the model had not
 * caught up yet. */
    double tf = e->rck.vbv_plan_t;
    if (e->vbv_joined) {
        tf = (e->vbv_jpk > 0 ? e->vbv_jpk : e->vbv.fill) / e->vbv.size - 0.5;
        if (tf < e->rck.vbv_plan_tj) tf = e->rck.vbv_plan_tj;
        if (tf > e->rck.vbv_plan_t) tf = e->rck.vbv_plan_t;
    }
    double T = tf * e->vbv.size;
    int nb = e->nbuf;
    int n = nb + 1;
    double end_need = fill >= T ? T : fill + (T - fill) * (n / (H > 1 ? H : 1));
    /* An intra frame is one frame's spend, not a rate: asking its burst to
 * end above where it started squeezes exactly the frame the whole shot
 * predicts from. It may take the buffer down to half the target level;
 * below that the ordinary rule applies again. */
    if (type == 0 && fill > 0.5 * T && end_need > 0.5 * T)
        end_need = 0.5 * T;
    /* a cut coded as a P has no B frames whose arrival pays for it */
    if (type == 1 && rcp_vbv_jump(e, type, C))
        end_need = 0.5 * fmin(T, fill);
    int aoff = frame_qp(e, type, is_ref) - e->qp;   /* I takes its offset */
    for (int base = e->qp; base <= 51; base++) {
        double f = fill;
        int ok = 1;
        for (int j = 0; j < n && ok; j++) {
            int cq = j == 0 ? base + aoff : base + 1;   /* B: the smallest cascade step */
            if (cq > 51) cq = 51;
            double c = j == 0 ? C : e->rcp_bcvi[j - 1];
            double bits = (j == 0 ? va : vb) * c / pow(2.0, (cq - 12) / 6.0);
            if (bits > 0.9 * f) ok = 0;
            f = rcbuf_refill(&e->vbv, f - bits);
        }
        if (ok && f >= end_need)
            return base;
    }
    return 51.0;
}

/* the most an anchor may take: it leaves a reserve for the pictures after it, at
 * most half of what the buffer holds */
#define KEY_RESERVE_BUF 0.125   /* of the buffer */
#define KEY_RESERVE_PICS 4.0    /* pictures (fields if interlaced) of arrival, for a short buffer */
#define SEG_BLIND_P 0.05        /* of what the segment may still spend */
double vbv_anchor_limit(const yah264_encoder_t *e, double fill, int type)
{
    const struct vbv_seg *g = &e->vseg;
    double pics = KEY_RESERVE_PICS * (e->fields && !e->fld_second ? 2 : 1);     /* the other field may cost as much */
    double reserve = fmax(KEY_RESERVE_BUF * e->vbv.size, pics * e->vbv.rate);
    double room = fmax(fill - reserve, 0.5 * fill);
    /* the first P frame of a segment handed on, with nothing to price it by */
    if (type == 1 && g->ratio < 0.0 && g->to_end && g->den <= 1.0)
        room = fmin(room, SEG_BLIND_P * (fill + g->to_end * e->vbv.rate - e->vbv_seg_h));
    return fmin(vbv_fit_limit(e, fill), fmax(room, 0.01 * e->vbv.rate));
}

/* capped CRF: `left` in the buffer takes the next picture, and half of what
 * arrives before a handoff can bring it back */
int vbv_seg_holds(const yah264_encoder_t *e, double left)
{
    double back = e->vseg.to_end ? e->vbv_seg_h - 0.5 * (double)e->vseg.to_end * e->vbv.rate : 0.0;
    return left >= fmax(back, e->vbv.rate);
}

/* The base QPs capped CRF's buffer asks of the next n pictures, whose cost is c
 * bits at qscale 1. Content that recovers by itself keeps its CRF QP:
 *   near  the pictures just ahead leave the buffer a reserve (P frames; a key
 *         is measured)
 *   end   a segment that hands its buffer on brings it back
 *   run   everything up to a key a buffer length or more away, keys included,
 *         fits what arrives. it holds only while the content outruns the cap */
struct seg_want { double near, end, run; };
#define SEG_NEAR 14         /* pictures: a burst of rate twice the cap drains as many frames' arrival */
#define SEG_NEAR_LOW 0.1    /* of the buffer, or KEY_RESERVE_PICS */
#define SEG_NEAR_LOW_IR 0.2 /* ...under intra refresh, where a cut can't become a key */
#define SEG_HORIZON 3       /* buffer lengths: past that the level hardly moves the plan */
#define SEG_REFILL 0.06     /* share of the arrival run may set aside to get there */
#define SEG_SPARE 3.0       /* pictures of arrival end aims over the level, about a burst */
#define SEG_SPARE_MIN 0.75  /* ...where that leaves this share of the arrival to spend */
#define SEG_LEAST 0.1       /* share of the arrival a plan may always spend */
#define SEG_BLIND_KEY 0.42  /* of what a segment may spend: a key with nothing to price the rest by */

/* the cost of the next h pictures. those not coded yet cost what the last ones
 * did for half a buffer length, then what the longer run did: a burst isn't
 * priced as if it lasted */
static double vbv_seg_work(const yah264_encoder_t *e, double c, int n, int type, long h)
{
    const struct vbv_seg *g = &e->vseg;
    long keyint = (long)(e->param.keyint > 0 ? e->param.keyint : 1) * (e->fields ? 2 : 1);
    long m = g->to_key > n ? g->to_key : n;
    long keys = h > m ? 1 + (h - m - 1) / keyint : 0;
    double now = g->den > 0.0 ? g->num / g->den : vbv_seg_prior(e, c);
    double run = g->run_den > 0.0 ? g->run_num / g->run_den : now;
    double left = (double)(h - n - keys), lead = fmin(left, 0.5 * e->vbv.size / e->vbv.rate);
    return c + lead * now + (left - lead) * run + (double)keys * (type == 0 ? c : g->key_w * g->icost);
}

static double vbv_seg_qp(double work, double room)
{
    return 12.0 + 6.0 * log2(work / room);
}

static struct seg_want vbv_seg_wants(const yah264_encoder_t *e, double c, int n, int type, double fill)
{
    const struct vbv_seg *g = &e->vseg;
    double rate = e->vbv.rate, size = e->vbv.size;
    long keyint = (long)(e->param.keyint > 0 ? e->param.keyint : 1) * (e->fields ? 2 : 1);
    long len = (long)fmax(size / rate, 1.0);
    struct seg_want w;

    long h = n + SEG_NEAR;
    double low = fmax((e->ir_on ? SEG_NEAR_LOW_IR : SEG_NEAR_LOW) * size, KEY_RESERVE_PICS * rate);
    double all = (double)h * rate;
    if (!e->ir_on)
        low = fmin(low, 0.5 * fill);
    w.near = vbv_seg_qp(vbv_seg_work(e, c, n, type, h), fmax(fill + all - low, SEG_LEAST * all));

    w.end = 0.0;
    if (g->to_end && g->to_end <= SEG_HORIZON * len) {
        /* aim over the level, so the last pictures needn't make up a miss, or
         * down to what the next segment assumes rather than starve them */
        h = g->to_end > n ? g->to_end : n;
        double aim = e->rck.vbv_seg_frac * size;
        all = (double)h * rate;
        double room = fmax(fill + all - aim - SEG_SPARE * rate,
                           fmin(fill + all - e->vbv_seg_h, SEG_SPARE_MIN * all));
        room = fmax(room, SEG_LEAST * all);
        w.end = vbv_seg_qp(vbv_seg_work(e, c, n, type, h), room);
        if (type == 0 && g->ratio < 0.0 && g->den <= 0.0)
            w.end = fmax(w.end, vbv_seg_qp(c, SEG_BLIND_KEY * room));
    }

    for (h = g->to_key > n ? g->to_key : n; h < len; h += keyint) ;
    if (h > SEG_HORIZON * len)
        h = SEG_HORIZON * len > n ? SEG_HORIZON * len : n;
    all = (double)h * rate;
    w.run = vbv_seg_qp(vbv_seg_work(e, c, n, type, h),
                       fmax(fill + all - SEG_LEVEL * size, (1.0 - SEG_REFILL) * all));
    return w;
}

static double vbv_seg_min(const yah264_encoder_t *e, const struct seg_want *w)
{
    return e->vseg.bound ? fmax(w->end, w->run) : w->end;
}

/* what the buffer asks at an anchor's decide, before it is coded; nothing with
 * nothing measured to price it by */
static struct seg_want vbv_seg_plan(const yah264_encoder_t *e, int type, int is_ref, double fill)
{
    const struct vbv_seg *g = &e->vseg;
    int n = type != 0 && is_ref ? 1 + e->nbuf : 1;
    double c = type == 0 ? g->key_w * g->icost : g->den > 0.0 ? n * g->num / g->den : 0.0;
    return c > 0.0 ? vbv_seg_wants(e, c, n, type, fill) : (struct seg_want){ 0.0, 0.0, 0.0 };
}

/* an anchor's base QP, base or what the buffer needs over it. off is what a zone
 * puts on top */
#define SEG_OVERLOAD 6.0    /* QP over the CRF's that says the content outruns the cap, not a burst */
#define SEG_STEP 3.0        /* QP an anchor may rise where the buffer isn't near its reserve */
static double vbv_seg_decide(yah264_encoder_t *e, int type, int is_ref, double fill, double base, double off)
{
    struct vbv_seg *g = &e->vseg;
    if (type == 0)
        vbv_seg_note_key(e, g->key_w * g->icost, fill);
    struct seg_want w = vbv_seg_plan(e, type, is_ref, fill);
    if (w.near - off > base + 0.5 || w.run - off > base + SEG_OVERLOAD)
        g->bound = 1;
    else if (w.run - off <= base)
        g->bound = 0;
    double q = vbv_seg_min(e, &w);
    if (type == 1)
        q = fmax(g->last > 0.0 ? fmin(q, g->last + SEG_STEP) : q, w.near);
    return fmax(base, q - off);
}

/* the base QP the next P anchor gets from a buffer at fill, by the rate factor of
 * the last one. rcp_vbv_walk answers whether its burst fits at that QP */
static double vbv_seg_next(yah264_encoder_t *e, double fill)
{
    struct vbv_seg keep = e->vseg;      /* the decide moves it */
    double q = vbv_seg_decide(e, 1, 1, fill, fmax(e->crf_pre_qp, qp_bound(e, e->crf_pre_qp)), 0.0);
    e->vseg = keep;
    return q;
}

/* a built key over its share of the segment */
double vbv_key_share(yah264_encoder_t *e, double bits)
{
    int base = frame_qp(e, 0, 1) - frame_casc(e, 0, 1);
    double c = bits * pow(2.0, (base - 12) / 6.0), fill = rcp_vbv_vfill_bound(e, 1);
    vbv_seg_note_key(e, c, fill);
    struct seg_want w = vbv_seg_wants(e, c, 1, 0, fill);
    return pow(2.0, (vbv_seg_min(e, &w) - base) / 6.0);
}

/* a pass 2 whose cap is at or under its target: what arrives past a full
 * buffer is never delivered, so a frame with room spends it */
static int tp_cbr(const yah264_encoder_t *e)
{
    return e->tp_pass >= 2 && e->param.rc.vbv_maxrate <= e->param.rc.bitrate;
}

/* VBV clip against the virtual buffer. At an
 * anchor decide the pending set is empty (zero-lag, unless rcp_vbv_lag_gate let
 * two bursts overlap) and this IS the serial computation; only in-burst B decides see the conservative bound, and only in
 * pipelined (non-tight) bursts -- a tight burst's pending set is empty too
 * (pops at fill). */
static void rcp_vbv_clip(yah264_encoder_t *e, double C, int type, int is_ref)
{
    e->vbv_ndec++;
    double vs = rcp_vbv_scale_eff(e, type);
    if (vs <= 0.0)
        return;                             /* nothing calibrated yet */
    double fill = rcp_vbv_vfill(e, 0);      /* entry not pushed yet: walk them all */
    /* a pass 2's corridor reads the frames already coded at their real size;
     * the fit test keeps the predictions' margin, whose reserve carries a
     * scene change */
    e->tp_fill_gap = e->tp_pass >= 2 ? vbv_vfill(e, 0, 1, VBV_RHI, 0.0) - fill : 0.0;
    /* The extrapolation guard the pipelined B decides already have, for the
 * anchor of a burst that is not tight: that anchor is coded where no
 * measured-size retry can reach it (the stair publishes its rows to the B
 * leaves as it goes), so it must not dive far below the QP regime its
 * scale was measured at. samsung at a 480 kbit cap: a static run calibrated
 * the P scale at QP 46, the cut's anchor decided 27, predicted 21 kbit and
 * coded 464 kbit. */
    /* ...and only where such an anchor exists: with no worker pool every frame
 * takes the serial emit and its measured-size retry, so the floor there
 * only holds back an anchor the retry already covers (samsung CRF+VBV at
 * one thread read +3.6% BD-VMAF-NEG with the floor, -3.2% without). */
    /* ...and in a burst only the gate's second walk sent serial, which
     * would otherwise have been one: held to the fit test alone, an anchor
     * that dove to QP 25 kept 42% of the buffer and the B frames after it
     * went to 51 (tears of steel 1080p, 740 kbit cap and buffer, three
     * threads) */
    if (type != 2 && (!vbv_serial_now(e) || e->rcp_vbv_bstight) && e->pool
        && e->bm_rvbv.have[type]) {
        int lo = rcbm_qp_floor(&e->bm_rvbv, type, VBV_QPD);
        if (e->qp < lo) e->qp = lo > 51 ? 51 : lo;
    }
    int coded = frame_qp(e, type, is_ref);
    double qscale = pow(2.0, (coded - 12) / 6.0);
    double pred = vs * C / qscale;
    /* a still picture's overshoot says nothing about one many times as complex */
    if (e->rcp_vbv_shock > 1.0 && !rcp_vbv_jump(e, type, C))
        pred *= e->rcp_vbv_shock;   /* recent overshoot: distrust the model */
    /* The budgets on the VIRTUAL fill -- the buffer after the in-flight frames
 * are charged. An
 * anticipated occupancy rather than a committed one, so a drain already in
 * flight is answered now instead of one burst later. */
    double limit = vbv_limit(e, fill, 1);
    double newqp = e->qp;
    /* a raise starts where --qpmin codes, or it changes nothing */
    int hold = frame_qpmin_hold(e, type, is_ref);
    /* capped CRF measures a frame where it can, rather than trust a scale that
     * a key has just raised */
    int measured = vbv_seg_on(e) && vbv_bounded_now(e);
    if (limit > 0.0 && pred > limit && !measured) {     /* over budget: shrink the frame */
        newqp = e->qp + hold + 6.0 * log2(pred / limit);
    } else if (e->vbv_cbr || tp_cbr(e)) {
        /* Spend spare buffer only at CBR (serial rule -- see vbv_cbr's init:
 * capped VBR fills at maxrate and this branch would chase it). */
        /* by the frames' real sizes, as the reserve reads it: what a full
         * buffer turns away is lost, and the predictions' margin hid it */
        double room = rcbuf_overflow(&e->vbv, fill + e->tp_fill_gap);
        /* a pass 2 spends no more than its budget allows: a 10-frame clip at
         * 900/900/900 spent its opening buffer and came out a third over */
        if (tp_cbr(e) && e->tp_spare >= 0.0 && room > e->tp_spare)
            room = e->tp_spare;
        /* a pass-2 GOP spends down to the level the next one joins at by its
         * last frame: the next GOP assumes only that level, so what is left
         * above it is never spent */
        if (tp_cbr(e) && e->vbv_exit_n > 0) {
            int rem = e->vbv_exit_n - e->vbv_ndec;
            if (rem < 0) rem = 0;
            double r2 = fill + e->vbv.rate - (e->vbv_seg_h + rem * e->vbv_exit_k * e->vbv.rate);
            if (r2 > room) room = r2;
        }
        if (room > 0 && pred < room) {
            newqp = e->qp + 6.0 * log2(pred / room);
            /* down only as far as the type's own scale tells */
            const struct rc_bmodel *m = &e->bm_rvbv;
            double lo = m->have[type] ? m->qp[type] - VBV_QPD : e->qp;
            newqp = fmax(newqp, fmin(lo, e->qp));
        }
        /* ...and at most --qpstep under its plan: a B frame pass 1 coded at
         * almost no bits predicts as nothing, and one dove 8 QP at once */
        if (tp_cbr(e) && newqp < e->qp - e->qp_step)
            newqp = e->qp - e->qp_step;
    }
    if (type != 2 && vbv_plan_on(e)) {
        double pq = vbv_burst_plan_qp(e, C, type, is_ref, fill);
        if (pq > newqp) newqp = pq;
    }
    if (type != 2 && vbv_seg_on(e)) {
        /* frames still in flight count at what they're expected to take: at the
         * fit test's margin they would raise content that fits its cap */
        double q = vbv_seg_decide(e, type, is_ref, vbv_vfill(e, 0, 0, 1.0, 0.0), e->qp + hold,
                                  frame_zone_qp(e) - e->qp);
        if (q > e->qp + hold)
            newqp = fmax(newqp, q);
    }
    if (type == 1 && e->vseg.floor > 0) {
        /* an anchor much finer than a starved key codes the key again */
        newqp = fmax(newqp, e->vseg.floor);
        e->vseg.floor -= is_ref ? 1 + e->nbuf : 1;      /* a QP a picture */
    }
    coded -= hold;
    newqp = crf_max_clip(e, e->qp + hold, newqp, coded - e->qp);
    int q = (int)lround(newqp);
    if (q < 1) q = 1;              /* the VBV loop's own floor, below --qpmin */
    /* the bound is on the coded QP: an intra frame codes under its base, so
 * its base may rise that far past the ceiling, or a starved all-intra
 * stream stops 3 QP short of what the buffer needs */
    int lift = coded < e->qp ? e->qp - coded : 0;
    int qlo = e->qp_min, qhi = e->qp_max;
    const struct ctl_slot *cs = ctl_slot_at(e, e->cur_disp);
    if (cs) { qlo = cs->qp_min; qhi = cs->qp_max; }   /* a live QP_LIMITS event */
    if (q < qlo) q = qlo;
    if (q > qhi + lift) q = qhi + lift;
    /* An intra frame the buffer raised: the anchors that refine it are
 * the ones the bits model cannot price (see the burst gate). */
    if (type == 0 && e->crf_on && !e->abr_on)
        e->rcp_posti_left = q - e->crf_pre_qp - hold >= e->rck.vbv_posti_raise ? (int)e->rck.vbv_posti_n : 0;
    if (type != 2)
        e->vseg.last = q;
    e->qp = q;
    e->chroma_qp = y264_chroma_qp(q, e->param.chroma_qp_index_offset);
    e->tp_fill_gap = 0.0;
}

/* the burst gate's walk: the coming anchor and its B frames through the
 * buffer at r_hi times their predictions, or at kmin bits x qscale per
 * complexity when that's more; 1 if any prefix underflows, or the burst leaves
 * less than need. plan is the anchor's QP where it's known, 0 otherwise */
static int rcp_vbv_walk(const yah264_encoder_t *e, double rhi, double kmin, double need, double plan)
{
    double fill = vbv_vfill(e, 0, 0, rhi, kmin);
    double vs1 = rcp_vbv_scale_eff(e, 1);
    int tight = 0;
    /* The anchor at the current base QP (type-1 frame_qp offset is 0)... */
    /* under CRF+VBV and CBR, after a raised anchor the next decide may
 * drop to the extrapolation guard (QPD under the regime): price the anchor
 * there, with the model's error off its regime (about 2x per 6 QP). */
    double gq = e->qp, ext = 1.0;
    double rfq = e->crf_on && !e->abr_on ? e->crf_pre_qp
               : e->vbv_cbr && e->abr_rf2 && e->abr_qp > 0 ? e->abr_qp + e->crf_dc : 0.0;
    if (rfq > 0 && rfq < gq && e->bm_rvbv.have[1]) {
        double reg = e->bm_rvbv.qp[1], lo = reg - VBV_QPD;
        gq = rfq > lo ? rfq : lo;
        if (gq < reg) ext = pow(2.0, (reg - gq) / 6.0);
    }
    if (plan > 0.0) {
        double reg = e->bm_rvbv.qp[1];
        gq = plan;
        ext = e->bm_rvbv.have[1] && gq < reg ? pow(2.0, (reg - gq) / 6.0) : 1.0;
    }
    double q = pow(2.0, (gq - 12) / 6.0);
    /* r_hi and ext are independent errors, so they compound where a pool
 * codes on predictions; one thread re-codes against the measured size */
    double mg = ext > rhi ? ext : rhi;
    if (e->pool && ext > 1.0)
        mg = ext * rhi;
    fill -= fmax(mg * vs1, kmin) * e->rcp_arr_cvi / q;     /* removed, then refilled */
    if (fill < 0) tight = 1;
    fill = rcbuf_refill(&e->vbv, fill);
    /* ...then the B's at the smallest cascade offset (+1) over the QPD
 * floor the pipelined decide will enforce: the most-bits bound over
 * every pyramid depth, in the regime the model can speak to. */
    double vs2 = rcp_vbv_scale_eff(e, 2);
    double bqp = e->qp + 1;
    if (e->bm_rvbv.have[2]) {
        int lo = rcbm_qp_floor(&e->bm_rvbv, 2, VBV_QPD);
        if (bqp < lo) bqp = lo;
    }
    double qb = pow(2.0, (bqp - 12) / 6.0);
    for (int i = 0; i < e->nbuf && !tight; i++) {
        fill -= fmax(rhi * vs2, kmin) * e->rcp_bcvi[i] / qb;
        if (fill < 0) tight = 1;
        fill = rcbuf_refill(&e->vbv, fill);
    }
    return tight || fill < need;
}

/* capped CRF, near the end of a segment that hands its buffer on: too few frames
 * are left to win back a missed prediction, so they are measured */
#define SEG_LAST 8          /* frames */
int vbv_seg_last(const yah264_encoder_t *e)
{
    return vbv_seg_on(e) && e->vbv_exit_n > 0
        && e->vbv_exit_n - e->vbv_ndec <= SEG_LAST * (e->fields ? 2 : 1);
}

/* The anchor codes against the previous anchor, across every B of its burst, so
 * it costs at least what the costliest of them does against its neighbour; its
 * own cost against the previous display frame can collapse where theirs does
 * not (samsung, frame 33: 12k against 1.5M, 89 kbit predicted, 448 kbit coded
 * into a 720 kbit buffer). */
static void vbv_floor_anchor(yah264_encoder_t *e)
{
    for (int i = 0; i < e->nbuf; i++)
        if (e->rcp_bcvi[i] > e->rcp_arr_cvi)
            e->rcp_arr_cvi = e->rcp_bcvi[i];
}

/* 1 when the coming burst's complexity is VBV_CJUMP or more away from what the
 * bits model was calibrated on */
static int vbv_regime_jump(const yah264_encoder_t *e)
{
    double cj = VBV_CJUMP;
    /* Content-jump guard: the scale is calibrated on the regime it has
     * SEEN; a coming frame whose complexity jumps far past it (missed
     * cut, fade-end flash) breaks the model by more than any fixed
     * multiplier. Take the serial schedule for that burst. */
    if (e->bm_rvbv.cplx[1] > 0 && e->rcp_arr_cvi > cj * e->bm_rvbv.cplx[1])
        return 1;
    if (!e->tp_pass && rcp_vbv_climb(e, e->rcp_arr_cvi))
        return 1;
    if (e->bm_rvbv.have[2] && e->bm_rvbv.cplx[2] > 0)
        for (int i = 0; i < e->nbuf; i++)
            if (e->rcp_bcvi[i] > cj * e->bm_rvbv.cplx[2])
                return 1;
    /* ...and a COLLAPSE the same distance the other way. A complexity
     * far below the calibrated regime is no safer: the anchor of samsung's
     * burst at frame 33 read a complexity of 12k against 1.5M on its own
     * B frames, predicted 89 kbit and coded 500 kbit into a 720 kbit
     * buffer. Tight sends it down the serial schedule, where the
     * measured-size bound catches what the prediction cannot. */
    return e->bm_rvbv.cplx[1] > 0 && e->rcp_arr_cvi * cj < e->bm_rvbv.cplx[1];
}

/* decays 0.7 over four frames, however the bursts fall */
static void vbv_bshock_decay(yah264_encoder_t *e)
{
    double dk = e->rcp_vbv_bshock * pow(0.7, (e->nbuf + 1) / 4.0);
    e->rcp_vbv_bshock = dk > 1.0 ? dk : 1.0;
}

/* Capped CRF, at an anchor's arrival with the last burst in flight: 1 when the
 * buffer holds the frames of both bursts at VBV_LAG_RHI times their predictions,
 * or at the recent overshoot when that's more, and at VBV_LAG_KMAX. The burst is
 * then decided on predictions. On 0 the caller drains everything and runs rcp_vbv_gate. */
int rcp_vbv_lag_gate(yah264_encoder_t *e)
{
    rcp_commit_filled(e);
    vbv_floor_anchor(e);
    if (rcp_warm(e) || rcp_vbv_rewarm(e) || e->rcp_posti_left > 0 || rcp_vbv_scale_eff(e, 1) <= 0.0
        || vbv_regime_jump(e))
        return 0;
    double plan = vbv_seg_next(e, vbv_vfill(e, 0, 0, 1.0, 0.0));
    if (e->qp - plan >= VBV_SEG_DROP)
        return 0;
    if (rcp_vbv_walk(e, fmax(VBV_LAG_RHI, fmax(e->rcp_vbv_shock, e->rcp_vbv_bshock)), VBV_LAG_KMAX, 0.0, plan))
        return 0;
    vbv_bshock_decay(e);
    e->rcp_vbv_tight = e->rcp_vbv_bstight = 0;
    return 1;
}

/* Per-burst VBV fallback trigger, at anchor ARRIVAL on the API thread with
 * every in-flight frame already retired (the caller drains first). First
 * commits filled tail -- the same position in decide order the anchor's
 * own commit-all would use, so the ledger this reads equals what the decide
 * will read. Then simulates the coming burst's worst case: each frame charged
 * r_hi times its model prediction at the current base QP (the +-4 swing limit
 * bounds the drift the estimate misses; r_hi covers the rest). If any prefix
 * of that trajectory underflows, the burst runs the serial K=0 schedule --
 * stair/fpipe disengaged, rc_waits forced, entries popping at fill -- which
 * is byte-for-byte the serial VBV information flow. Deterministic: reads only
 * decided state (config + content), never timing or thread count. */
void rcp_vbv_gate(yah264_encoder_t *e, int is_idr)
{
    rcp_commit_filled(e);
    vbv_floor_anchor(e);
    int tight = 1;
    double vs1 = rcp_vbv_scale_eff(e, 1);
    double plan = vbv_seg_on(e) && !is_idr ? vbv_seg_next(e, e->vbv.fill) : 0.0;
    if (!rcp_warm(e) && !rcp_vbv_rewarm(e) && !is_idr && vs1 > 0.0) {
        /* Warm phase is serial-tight anyway; an IDR burst has no trailing B's
 * to ride predictions (pre-IDR B's flush as P frames, each deciding
 * on full actuals) and its intra spike is the classic underflow shape
 * -- stay serial there and reconcile exactly. */
        double rhi = VBV_RHI;
        if (e->rcp_vbv_shock > rhi)
            rhi = e->rcp_vbv_shock;     /* recent overshoot widens the margin */
        /* capped CRF: the last bursts before a handoff are measured, and any
         * that could miss it */
        double need = vbv_seg_on(e) && e->vbv_exit_n > 0
                    ? vbv_exit_need(e, (1 + e->nbuf) * (e->fields ? 2 : 1)) : 0.0;
        /* content harder than the scale was measured on, or that the last
         * pictures don't predict, may code at any price */
        double cx = e->rcp_arr_cvi;
        int fresh = cx > VBV_CLIMB * e->bm_rvbv.cplx[1] || cx > VBV_NEW * e->vseg.icost;
        double kmin = vbv_seg_on(e) && e->pool && fresh ? VBV_LAG_KMAX : 0.0;
        tight = vbv_regime_jump(e) || vbv_seg_last(e) || rcp_vbv_walk(e, rhi, kmin, need, plan);
    }
    /* Y264_VBV_POSTI (default 1; 0 = the output before 2026-10-12): under
 * capped VBR the anchor that follows an intra frame takes the serial
 * schedule, where it is re-coded
 * against its measured size. It is the one inter frame the model cannot
 * price: its scale was measured on frames predicted from a reference of
 * their own quality, and this one refines an intra frame the buffer may
 * just have raised 10 QP above it, so it codes most of the picture again.
 * Big Buck Bunny 1080p at 1087 kbit/s, a cut 36 frames into an instance:
 * the intra frame went out at QP 45, the P after it was decided at QP 33
 * against a limit of 350 kbit and coded 854 kbit, 39% of the buffer, with
 * 18% in it. Nothing downstream can pay that back. One burst per intra
 * frame. */
    /* ...and so does the anchor after one the buffer raised (3 QP or more
 * above the rate factor's): with the intra frame's successor held, the
 * blow-up moved one anchor on, a P at QP 33 over a P at QP 41 coding
 * 615 kbit. The base QP read here is still the last anchor's. */
    if (!tight && e->rck.vbv_posti && e->abr_on && !e->vbv_cbr && !e->tp_pass
        && (e->last_anchor_type == 0 || (e->abr_rf2 && e->abr_qp > 0 && e->qp - (e->abr_qp + e->crf_dc) >= 3.0)))
        tight = 1;
    /* Y264_VBV_LOW (default 0.25; 0 = off, the output before 2026-10-12):
 * under capped VBR a burst that starts with less than this fraction of the
 * buffer committed takes the serial schedule. Down there one mispredicted
 * frame is an underflow, and the fit test only ever sees predictions.
 * With Y264_VBV_POSTI, on a 10-minute 720p title at six threads: BD-VMAF-NEG
 * against the reference +1.11% -> +0.33%, lowest occupancy still about
 * 20% of the buffer.
 * One thread already codes every frame on the serial schedule, so its
 * bytes do not move. */
    /* CRF+VBV: the anchors right after an intra frame the buffer raised
 * vbv_posti_raise QP or more over the rate factor take the serial
 * schedule. Each refines a picture coded far below the quality its bits
 * model was measured on, so it codes much of the picture again: samsung
 * at a 480 kbit cap, two threads, the second anchor after an intra frame
 * raised from 26 to 44 predicted 50 kbit and coded 296 kbit into 276. */
    if (e->rcp_posti_left > 0) {
        e->rcp_posti_left--;
        tight = 1;
    }
    /* CBR: a burst whose rate factor sits more than vbv_cbr_dive under the QP
 * regime the bits model was calibrated at takes the serial schedule. The
 * buffer has no headroom above the delivery, and the model under-predicts
 * an anchor decided below its regime by more than any margin covers:
 * sintel at a 1224 kbit CBR on four threads, rate factor at 17 against a
 * regime of 25, an anchor predicted at 366 kbit coded 1149 kbit. A priced
 * walk alone (above), a fixed 3-4x margin or a margin from the recent
 * prediction error let one through at 55-80% serial. With the priced walk,
 * dive 2 / 3 / 4 / 6 on sintel's four CBR rungs at four and six threads,
 * three runs each: 3 is the largest with no underflow in any run, 4 and 6
 * underflow on most; 2 keeps a QP of margin under that edge. CBR frames on
 * the serial schedule over the band cells at six threads: 19.5% (main
 * 12.7%; 16.8% at 3). */
    if (!tight && e->vbv_cbr && e->bm_rvbv.have[1] && e->abr_qp > 0
        && e->abr_qp + e->crf_dc < e->bm_rvbv.qp[1] - e->rck.vbv_cbr_dive)
        tight = 1;
    if (!tight && e->rck.vbv_low > 0.0 && e->abr_on && !e->vbv_cbr && !e->tp_pass
        && e->vbv.fill < e->rck.vbv_low * e->vbv.size)
        tight = 1;
    /* CBR and a declared HRD leave no headroom for a prediction to miss
 * into: on a pool their bursts take the serial schedule and the re-encode
 * (not pass 1 of a two-pass, which nothing holds to the buffer) */
    if ((e->vbv_cbr || (e->hrd_on && e->tp_pass != 1)) && e->pool)
        tight = 1;
    /* capped VBR with a buffer of a few pictures, or under two B runs plus
     * anchors, has CBR's headroom: one missed anchor fills it, so a pooled
     * burst goes serial */
    if (!tight && e->pool && e->abr_on && !e->vbv_cbr && !e->tp_pass && e->vbv.rate > 0.0
        && e->vbv.size < fmax(VBV_SHORT, 2.0 * (e->bframes + 1)) * e->vbv.rate)
        tight = 1;
    /* capped CRF: an anchor finer than the last codes that picture again, which
     * the bits model can't price, so it is measured */
    if (!tight && e->pool && plan > 0.0 && e->qp - plan >= VBV_SEG_DROP)
        tight = 1;
    /* capped CRF on a pool: walk the burst again at the margin the
 * measured-size bound has been catching. a bounded frame's raise re-prices
 * its prediction, so the accounted shock above never sees the miss, and an
 * anchor dropping back toward the rate factor after a raised run is priced
 * off its regime, where an anchor can code several times its prediction.
 * a burst only this walk sends serial would otherwise have coded on its
 * predictions, held to nothing. one thread re-codes every frame against its
 * measured size already, so it is left alone */
    e->rcp_vbv_bstight = 0;
    if (!tight && e->pool && e->crf_on && !e->abr_on && !is_idr && !rcp_warm(e)
        && rcp_vbv_scale_eff(e, 1) > 0.0) {
        double rhi = e->rcp_vbv_shock > VBV_RHI ? e->rcp_vbv_shock : VBV_RHI;
        if (e->rcp_vbv_bshock > rhi && rcp_vbv_walk(e, e->rcp_vbv_bshock, 0.0, 0.0, plan)) {
            tight = 1;
            e->rcp_vbv_bstight = 1;
        }
    }
    vbv_bshock_decay(e);
    e->rcp_vbv_tight = tight;
}

/* a capped-CRF frame's first build, measured before the bound raises it:
 * how far it came out over its decide's prediction feeds the gate's second
 * walk, where the miss is a tenth of the buffer or more (small frames miss
 * by large ratios that no buffer feels) */
void rcp_note_first_build(yah264_encoder_t *e, double bits)
{
    if (e->rcp_n <= 0 || !e->pool)
        return;
    const struct rcp_pend *p = &e->rcp[(e->rcp_head + e->rcp_n - 1) % RCP_MAX];
    if (p->filled || p->vpred <= 0.0 || bits - p->vpred < 0.1 * e->vbv.size)
        return;
    double r = bits / p->vpred;
    if (r > 16.0) r = 16.0;
    if (r > e->rcp_vbv_bshock)
        e->rcp_vbv_bshock = r;
}

/* The lagged QP decision + entry push. Complexity C: type 0 = the source-only
 * intra SATD (computed here from src, exactly the serial signal); type 1/2 =
 * the ARRIVAL-captured lowres cost in e->rcp_cur_cme -- never recon, which
 * may be streaming under the staircase. The prediction is the model's own
 * expectation at the decided coded QP, so prediction error == model error and
 * the err*0.1 correction absorbs it. */
/* RF2 opening QP. The cumulative rate factor
 * never forgets its opening: a first second coded far from where the loop
 * settles is a deficit or surplus the proportional overflow term repays only
 * slowly (its window grows with sqrt(t)). A seed from the resolution alone opened
 * samsung 720p 1200 kbit/s at QP 33 (settles 29), bus CIF at 35 (settles 38),
 * ducks 720p 28 Mbit/s at QP 6 (settles 27) and riverbed at 15 (settles 34) --
 * the -14% / +18% board misses. A fixed opening QP for every ABR encode
 * (what the reference encoder's first frames show) is right for foreman and wrong by 15 QP for stefan.
 * So the opening is fitted on the lookahead window: the median lowres inter
 * cost per macroblock of the frames that arrived before the first decide and
 * the target bits per macroblock,
 *   qp = 24.63 + 2.42 log2(cme/mb) - 4.12 log2(bits/mb), clamped 15..45,
 * in the rate factor's DC-free domain, fitted on fixed-QP encodes so the
 * rate term is read within each clip (docs/rate-control.md). */
/* The opening fit's input: the median lowres cost of the oldest 32 buffered
 * frames, -1 when fewer than two are usable. Its own function so that rate-
 * control replay can supply it (rcreplay.h). */
static double rf2_open_cme(const yah264_encoder_t *e, int *nusable)
{
    double v[32]; int n = 0;
    int nwin = rf2_window(e);
    for (int i = 0; i < e->la_n && i < nwin && n < (int)(sizeof v / sizeof v[0]); i++) {
        const struct la_entry *en = &e->la[(e->la_head + i) % e->la_cap];
        if (en->prev_cost > 0) v[n++] = (double)en->prev_cost;
    }
    *nusable = n;
    if (n < 2) return -1.0;
    for (int i = 1; i < n; i++) { double t = v[i]; int j = i; while (j > 0 && v[j-1] > t) { v[j] = v[j-1]; j--; } v[j] = t; }
    return n & 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* the median, over the same window, of each frame's lowres min(intra,
 * inter) cost over its intra cost: near 1 where nothing predicts from the
 * frame before (full-swing noise), so every frame costs about what an I
 * does */
static double rf2_open_iratio(const yah264_encoder_t *e)
{
    double v[32]; int n = 0;
    int nwin = rf2_window(e);
    for (int i = 0; i < e->la_n && i < nwin && n < 32; i++) {
        const struct la_entry *en = &e->la[(e->la_head + i) % e->la_cap];
        if (en->prev_cost > 0 && en->sum_icost > 0)
            v[n++] = (double)en->prev_cost / (double)en->sum_icost;
    }
    if (n < 2) return 0.0;
    for (int i = 1; i < n; i++) { double t = v[i]; int j = i; while (j > 0 && v[j-1] > t) { v[j] = v[j-1]; j--; } v[j] = t; }
    return n & 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* the form both lowres fits share, unclamped: a + b log2(cme/mb) +
 * c log2(bits/mb), on the median read at the opening (e->rf2_cme). */
static double rf2_fit(const yah264_encoder_t *e, double a, double b, double c)
{
    double nmb = (double)(e->width_in_mbs * e->height_in_mbs);
    return a + b * log2(e->rf2_cme / nmb) + c * log2(e->abr_target_bpf / nmb);
}

static double rf2_open_qp(yah264_encoder_t *e, int *flat)
{
    /* The lookahead ring at the first decide: every buffered frame's
 * min(intra, vs-previous) lowres sum, the same metric the rcp decide
 * reads per frame. The oldest entry is the frame being decided (its
 * inter cost is against nothing) and is skipped. */
    /* A FIXED window of the oldest 32 buffered frames, and no more than the
 * lookahead window itself, not "whatever the ring holds": la_n at the
 * first decide grows with the lookahead lead, which is a function of the
 * thread count, and a thread-dependent median made the opening QP (and
 * every later bit) differ between --threads 1 and 8 (review 2026-09-04).
 * Index 0 is the oldest BUFFERED frame -- the frame being decided was
 * already popped -- so it is a live sample. */
    int n = 0;
    la_th_wait_window(e);
    double cme = RCR_VAL(e->rcr, RCR_RF2CME, rf2_open_cme(e, &n));
    e->rf2_cme = cme;
    if (cme < 0.0) return 0.0;
    e->rf2_iratio = RCR_VAL(e->rcr, RCR_RF2IR, rf2_open_iratio(e));
    double nmb = (double)(e->width_in_mbs * e->height_in_mbs);
    if (nmb <= 0 || cme < 1.0 || e->abr_target_bpf <= 0) return 0.0;
    /* a lowres cost too small for the operating-point fit (flat 4K
 * animation, dark openings) takes the intra fit; the refit's steeper rate
 * term would read any high rate as flat */
    if (rf2_fit(e, e->rck.rf2_iseed_a, e->rck.rf2_iseed_b, e->rck.rf2_iseed_c) < 15) {
        *flat = 1;
        return 0.0;
    }
    /* CBR opens on the operating-point fit as it did: its buffer already
 * holds the rate, and the refit's opening (with the rules below that go
 * with it) ran short CBR buffers 3-4 points over on cut-heavy content */
    double qp = e->vbv_cbr
              ? rf2_fit(e, e->rck.rf2_iseed_a, e->rck.rf2_iseed_b, e->rck.rf2_iseed_c)
              : rf2_fit(e, e->rck.rf2_seed_a, e->rck.rf2_seed_b, e->rck.rf2_seed_c);
    if (qp < 15) qp = 15;
    if (qp > 45) qp = 45;
    return qp;
}

/* The opening when the lowres fit has nothing to say (fewer than two
 * buffered frames, or a fit below its floor): the same form fitted on the
 * opening frame's own cost, its full-res intra SATD per macroblock, and the
 * target bits per macroblock,
 *   qp = open_ia + open_ib log2(C/mb) + open_ic log2(bits/mb), clamped 10..48.
 * Coefficients and fit: rc_knobs_resolve. */
static double rfm_open_intra_qp(const yah264_encoder_t *e, double C)
{
    double nmb = (double)(e->width_in_mbs * e->height_in_mbs);
    double cpm = C / (nmb > 0 ? nmb : 1.0), bpm = e->abr_target_bpf / (nmb > 0 ? nmb : 1.0);
    if (cpm < 1.0) cpm = 1.0;
    if (bpm < 1.0) bpm = 1.0;
    double qp = e->rck.open_ia + e->rck.open_ib * log2(cpm) + e->rck.open_ic * log2(bpm);
    if (qp < 10) qp = 10;
    if (qp > 48) qp = 48;
    {   /* the opening I's offset under that level: see open_tex_* */
        double o = e->rck.open_tex_g * log2(e->rck.open_tex_t / cpm);
        if (o < 0) o = 0;
        if (o > e->rck.open_tex_m) o = e->rck.open_tex_m;
        ((yah264_encoder_t *)e)->rfm_open_ioff = o;
    }
    return qp;
}

/* the operating-point fit, read on coded QPs near each clip's own
 * operating point: its rate term is too flat to open on alone */
static double rf2_open_iqp(const yah264_encoder_t *e)
{
    double qp = rf2_fit(e, e->rck.rf2_iseed_a, e->rck.rf2_iseed_b, e->rck.rf2_iseed_c);
    return qp > 45 ? 45 : qp;            /* never under 15: rf2_open_qp took the flat route there */
}

/* The RF2 opening: the lowres fit, else the intra fit. When the lowres fit
 * ran and fell under its floor the content is flatter than anything the
 * intra fit was fitted on (flat 4K animation), and the intra fit opens that
 * far too high, so the opening goes open_imargin lower there. */
static double rfm_open_qp(yah264_encoder_t *e, double C)
{
    int flat = 0;
    double oq = rf2_open_qp(e, &flat);
    e->rfm_open_fb = oq <= 0;
    e->rf2_cold = 1;
    /* a dark fade at 1080p reads near 1 too, and is not noise */
    e->rf2_unpred = e->rf2_iratio > 0.9 && !rf2_dark(e);
    return oq > 0 ? oq : rfm_open_intra_qp(e, C) - (flat ? e->rck.open_imargin : 0.0);
}

/* the ledger's opening prior in the DC-free domain: the lower of the two
 * fits, so static content at a low rate keeps a good opening I (the
 * operating-point and intra fits were read on coded QPs: DC off) */
static double rfm_open_prior(const yah264_encoder_t *e, double oq, double dc)
{
    if (e->rfm_open_fb)
        return oq - dc;
    double iq = rf2_open_iqp(e);
    double p = iq - dc < oq ? iq - dc : oq;
    /* the refit reads noise's cost as a high rate's detail and opens low */
    if (rf2_unpredictable(e) && iq - dc > p)
        p = iq - dc;
    /* a dark opening's DC is strongly negative: keep its coded QP at 15 */
    return rf2_dark(e) && p + dc < 15.0 ? 15.0 - dc : p;
}

/* The rate-factor controller runs on the CRF path's field. Until now the absolute AQ anchor
 * and the anchor's frame-DC term (crf_frame_dc: the across-shot allocation,
 * worth 4-8% on multi-shot content under CRF) were CRF-only, so one-pass ABR
 * and capped VBR coded every shot at one base QP where our own CRF moves
 * several QP between a dark or flat shot and a busy one. On a 10-minute
 * 720p title at six threads plain ABR read 4.0% behind our own CRF curve
 * in BD-VMAF-NEG and reads 1.1% with it; capped VBR gains 0.9 points. Off
 * under CBR, which was not measured. With it the anchor's base QP is the
 * rate factor's QP plus the frame DC; the ledger credits each frame at its
 * coded QP minus that DC, so the factor converges on the constant-quality
 * level that spends the target, exactly a slowly adapted CRF. */
static int abr_dc_on(const yah264_encoder_t *e)
{
    return e->abr_rf2 && e->aq_abs && !e->vbv_cbr && !e->tp_pass;
}

void rcp_decide(yah264_encoder_t *e, int type, int is_ref,
                       pixel *const src[3])
{
    ctl_rc_land(e);
    double C = type == 0 ? RCR_VAL(e->rcr, RCR_FC, frame_complexity(e, src, 1)) : e->rcp_cur_cme;
    if (e->abr_on && type != 0) {
        double f = e->rcp_cur_cvi * 0.2;
        if (f > C) C = f;
    }
    /* VBV-model complexity: the robust source-energy metric, ONE lowres
 * domain for every type so the shared shock-propagation scale is
 * meaningful across types (cur_cvi is captured for anchors and B's
 * alike). */
    double Cv = e->rcp_cur_cvi;
    /* ZERO-LAG ANCHORS: every driver guarantees all prior actuals are staged
 * before a non-B decide (rc_waits drains the W2 pending for non-B frames;
 * the stair drains the fly burst before the launch decide), so anchors
 * commit the whole ledger here and decide on full actuals. Only B frames
 * decide on predictions -- their own burst's, corrected at the next
 * anchor. This halved the measured rate deviation vs the burst-lagged
 * anchor schedule and costs only the anchor-vs-burst-tail overlap the v4
 * window metric already showed was ~0.5-2 ms/anchor.
 *
 * Under Y264_RCP_LAG an ABR anchor takes whatever has its bits: the pop
 * bound alone kept a coded burst out of the decide that needed it. Fills come
 * at fixed joins, so timing doesn't enter. Two-pass keeps to the bound. */
    if (type != 2 && (e->rcp_lag == 0 || e->abr_on))
        rcp_commit_filled(e);
    /* the second field of a frame, which a group never starts at */
    int f2 = e->fields && e->rcp_last_disp == e->cur_disp && e->rcp_seq > 0;
    if (type != 2 && !f2 && e->rt_fit)
        rc_fit_step(e, atomic_load_explicit(&e->rcp_seq, memory_order_relaxed) + 1);
    double pend_pred = 0.0, pend_cq = 0.0, pend_cplxr = 0.0, pend_lo[3] = { 0.0, 0.0, 0.0 };
    int np = e->rcp_n;
    /* A5b (always on): under the rate-factor controller
     * an in-flight frame (decided, not yet coded) is predicted from ITS OWN
     * decide complexity times a per-type EMA of contribution per unit of
     * complexity, instead of the type's mean contribution. Only reachable with
     * Y264_RCP_LAG >= 1: at lag 0 every anchor drains the ring before it
     * decides, so the default schedule is byte-identical either way. The mean
     * form is what made the lag fail on sintel (+14.4% BD): a lagged burst over
     * the near-black opening credits each in-flight frame at the mean cost, far
     * above what a black frame spends, and the factor drifts before the actuals
     * land. */
    int rf2_inflight = e->abr_on && e->abr_rf2;
    double pend_mv = 0.0;
    double rf2_mean = e->rfm_owed > 0 ? e->rfm_work / (e->rfm_owed / e->abr_target_bpf) : 0.0;
    for (int i = 0; i < e->rcp_n; i++) {
        const struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
        pend_mv += p->slew_mv;
        if (rf2_inflight) {
            /* A5b: the frame's own complexity when its type is calibrated,
 * the type mean until then. Bits at its decided QP follow from the
 * same contribution (contrib = bits * qscale / rceq). */
            double c = e->bm_rf2kc.have[p->type] && p->cplx > 0 ? e->bm_rf2kc.k[p->type] * p->cplx : rf2_mean;
            pend_cplxr += c;
            pend_pred += (p->own_filled ? 1.0 : p->rs) * c * p->rceq / pow(2.0, (p->acc_qp - 12) / 6.0);
            pend_cq += p->cq;
            continue;
        }
        /* Re-evaluate the in-flight prediction against the CURRENT model:
 * when a pop just
 * recalibrated the scale, the standing predictions see the surge a
 * whole burst earlier. Pure function of (entry, ledger) state --
 * deterministic. ABR only; a 2-pass entry's scaleterm is static. */
        pend_pred += e->abr_on
                   ? (p->own_filled ? 1.0 : p->rs) * abr_scale_for(e, p->type) * p->rceq
                     / pow(2.0, (p->fqp - 12) / 6.0)
                   : p->pred;
        if (!e->abr_on && p->tp_rec >= 0 && tp_floor_bound(e, p->tp_rec))
            pend_lo[e->tp_stats[p->tp_rec].type] += p->pred;
        pend_cq += p->cq;
    }
    struct rcp_pend en;
    memset(&en, 0, sizeof en);
    en.tp_rec = -1;                             /* 0 is a valid record index */
    en.rs = 1.0;
    en.disp = e->cur_disp;
    en.f2 = (int8_t)f2;
    {
        /* the QP bounds in force on this frame, a live QP_LIMITS event's or
         * the encode's */
        const struct ctl_slot *cs = ctl_slot_at(e, e->cur_disp);
        en.qlo = (int8_t)(cs ? cs->qp_min : e->qp_min);
        en.qhi = (int8_t)(cs ? cs->qp_max : e->qp_max);
    }
    e->rcp_last_disp = e->cur_disp;
    /* the content's scene cut, not a key the caller or the cadence asked for */
    if (type == 0) {
        en.cut = (int8_t)e->rcp_cur_cut;
        e->rcp_cur_cut = 0;
    }
    en.type = (int8_t)type;
    en.rc_type = (int8_t)(e->fld_pic && e->fld_rc_type >= 0 ? e->fld_rc_type : type);
    en.is_ref = (int8_t)is_ref;
    en.cplx = C;
    en.bits = -1.0;
    double abr_scale_used = 0.0, tp_scaleterm = 0.0;
    int tp_have = 0;
    if (e->abr_on) {
        /* The old per-frame ABR equations against the VIRTUAL ledger: committed actuals
 * plus in-flight predictions, each pending frame owing one target_bpf. */
        /* The ledger this decide reads: the instance's own, or the totals of
 * every instance sharing one (yah264_encoder_rc_share). */
        double L_cplx = e->rfm_work, L_wanted = e->rfm_owed;
        double L_act = e->abr_cum_actual, L_tgt = e->abr_cum_target;
        /* The anchor's frame-DC term (see abr_dc_on): the rate factor and every
 * piece of its state (the ledger, the slew reference, the P track, the
 * opening) stay in the DC-free domain, and the DC lands on the coded
 * base QP only. */
        double dc = 0.0;
        if (abr_dc_on(e) && type != 2) {
            dc = RCR_VAL(e->rcr, RCR_CRFDC, crf_frame_dc(e, src));
            e->crf_dc = dc;
        }
        /* every reader of rf2_luma sits inside this window (the first
 * rfm_fb_t seconds of owed frames, degenerate ones not counted); past it
 * the value is stale and unused */
        if (e->abr_rf2 && !e->vbv_cbr && type != 2
            && (!e->rf2_opened || (e->rf2_cold && e->rfm_owed + e->rfm_drop < e->rck.rfm_fb_t
                                   * e->abr_target_bpf * (e->abr_fps > 0 ? e->abr_fps : 25.0))))
            e->rf2_luma = RCR_VAL(e->rcr, RCR_RF2LUMA, frame_luma_over_black(e, src));
        int shared = e->rc_shared && e->abr_rf2;
        if (shared) {
            if (!e->rc_shared_seeded) {
                /* The first decide of an instance that did not continue
 * another (rc_import) adds its opening -- one frame of prior at the
 * opening QP -- so the ledger's prior is the mean opening of every
 * GOP that started cold. */
                if (!e->rf2_opened && type != 2) {
                    double oq = rfm_open_qp(e, C);
                    rc_shared_add(e, pow(2.0, (rfm_open_prior(e, oq, dc) - 12.0) / 6.0) * e->abr_target_bpf,
                                  e->abr_target_bpf, 0.0, 0.0);
                }
                e->rf2_opened = 1;
                e->rc_shared_seeded = 1;
            }
            rc_shared_get(e, &L_cplx, &L_wanted, &L_act, &L_tgt);
            if (L_wanted <= 0.0) {          /* nothing in it yet: this instance's own */
                L_cplx = e->rfm_work; L_wanted = e->rfm_owed;
            }
        }
        double err = (L_act + pend_pred)
                   - (L_tgt + np * e->abr_target_bpf);
        double target = e->abr_target_bpf - err * RCP_GAIN;
        if (target < 200) target = 200;
        double scale = abr_scale_for(e, type);
        double rceq = pow(C, 1.0 - abr_qcomp_env());
        if (e->abr_rf2) {
            rceq = 1.0;
            if (type != 2) {                   /* B: anchor base + frame_qp cascade, as CRF */
                /* First is this INSTANCE's first decide (its opening frame),
 * even when a shared ledger already holds other instances' frames:
 * the slew is relative to this instance's own last decide, which
 * does not exist yet. */
                int first = e->abr_cum_actual <= 0 && np == 0;
                if (!e->rf2_opened && !shared) {
                    double oq = rfm_open_qp(e, C);
                    e->rfm_work = pow(2.0, (rfm_open_prior(e, oq, dc) - 12.0) / 6.0) * e->abr_target_bpf;
                    e->rfm_open_owed = -1.0;
                    e->rfm_open_left = e->pvmul > 1 ? e->pvmul : 1;
                    e->rf2_open_key = !e->rfm_open_fb && type == 0 && !e->vbv_cbr;
                    e->rfm_owed = e->abr_target_bpf;
                    e->rf2_opened = 1;
                    L_cplx = e->rfm_work;       /* the ledger read above predates the opening */
                    L_wanted = e->rfm_owed;
                }
                L_cplx = rfm_recent(e, L_cplx, L_wanted, shared);
                double n_done = L_wanted / e->abr_target_bpf;
                double wanted = L_wanted + np * e->abr_target_bpf;
                double work = L_cplx;
                if (rf2_inflight) work += pend_cplxr;
                else if (np > 0 && n_done > 0) work += np * (L_cplx / n_done);
                double qp_led = 12.0 + 6.0 * log2(work > 0 && wanted > 0 ? work / wanted : 1e-9);
                double fb = 0.0;
                if (!first) {
                    double win = rfm_window(e, wanted);
                    if (e->vbv_on && e->vbv.size > 0 && abr_vbvov_frac() > 0 &&
                        (e->vbv_cbr || e->rck.abr_vbvov_vbr > 0)) {
                        /* The window is tied to the buffer under CBR (A6).
 * Capped VBR takes a wider one, rck.abr_vbvov_vbr (0.75) of the
 * buffer, against its own bar (owner decision 2026-10-05: about +-6%
 * over a 6 s window; CBR keeps the tight one). 0.75 is the widest
 * that holds A6 inside it (stefan -4.8%, ducks +5.3% at the 1.5x
 * cap; 1.0 reads -6.6 / +6.1) and buys 0.7-2.7 BD points on tier S
 * VBR at one thread (foreman -8.0 -> -10.7%, stefan -7.9 -> -10.2%).
 * Both widen with the coded duration past rck.abr_vbvov_grow (6)
 * seconds as (t / grow)^rck.abr_vbvov_pow (1). */
                        double bps = e->abr_target_bpf * (e->abr_fps > 0 ? e->abr_fps : 25.0);
                        double t = bps > 0 ? (wanted + e->rfm_drop) / bps : 0.0;
                        double cap = (e->vbv_cbr ? abr_vbvov_frac() : e->rck.abr_vbvov_vbr) * e->vbv.size;
                        double g = e->rck.abr_vbvov_grow;
                        if (!e->vbv_cbr && g > 0 && t > g)
                            cap *= pow(t / g, e->rck.abr_vbvov_pow);
                        if (win > cap) win = cap;
                    }
                    /* The window belongs to the stream, not to an instance:
 * the bits a correction moves are per frame, and every frame reads the
 * same error however many instances code them. Scaling it by the live
 * instance count made the pull at six threads six times too weak
 * (real titles landed 9 to 19% under or 8 to 12% over); unscaled,
 * every rung of eight real-title cells lands within 6.6% of its
 * target. Kept under CBR, whose window is the buffer-tied one. */
                    if (shared && e->vbv_cbr)
                        win *= rc_shared_nlive(e);
                    fb = rfm_feedback_qp(e, err, win);
                }
                /* Mid-stream I frames take the P track (P domain; frame_qp's
 * -3 is the I/P offset). Every other anchor takes the slew-limited
 * ledger QP plus the feedback. The opening frame is unlimited and
 * becomes the slew reference. */
                double iq = type == 0 && !first && e->last_anchor_type != 0 ? rfm_itrk_qp(e) : -1.0;
                double qp;
                if (e->rt_done ? type == 0 && !first && e->last_anchor_type != 0 && e->rck.itrk_decay > 0.0
                                 && e->itrk_wt > 0.0 : iq > 0) {
                    qp = iq;
                } else {
                    double qp_lim = qp_led;
                    if (!first) {
                        double sl = e->rck.rfm_slew;
                        int open_win = 0;
                        /* cbr keeps its window after an intra-fit opening
 * only, as it always had: its buffer holds the rate, and the cold-opening
 * window ran short cbr buffers over */
                        if ((e->vbv_cbr ? e->rfm_open_fb : e->rf2_cold)
                            && !(rf2_unpredictable(e) && !e->rfm_open_fb)) {
                            double bps = e->abr_target_bpf * (e->abr_fps > 0 ? e->abr_fps : 25.0);
                            if (bps > 0 && (wanted + e->rfm_drop) / bps < e->rck.rfm_fb_t) {
                                open_win = 1;
                                sl = qp_led < e->slew_ref[1] || (!e->rfm_open_fb && !shared) ? e->rck.rfm_slew_fb
                                   : e->rfm_open_ioff > 0 ? e->rck.rfm_slew : e->rck.rfm_slew_fb_up;
                                /* on a fade from black in-flight frames are
 * priced at near-black cost: a full-step fall overshoots, then swings back */
                                if (qp_led < e->slew_ref[1] && np > 0 && !e->vbv_cbr && rf2_dark(e))
                                    sl = e->rck.rfm_slew;
                            }
                        }
                        /* after a live retarget the ledger follows at a whole step
                         * while the content's cost at the new rate is unproven */
                        if (rc_rt_slew_open(e, wanted) && sl < e->rck.rfm_slew_fb)
                            sl = e->rck.rfm_slew_fb;
                        qp_lim = rfm_slew_qp(e, qp_led, e->slew_ref[1], sl);
                        /* at most a step under the last QP whose bits are in: a few
                         * QP can multiply what a frame costs */
                        double lo = e->slew_ref[1] - pend_mv - e->rck.rfm_slew_fb * e->qp_step;
                        if (np > 0 && qp_lim < lo)
                            qp_lim = lo < e->slew_ref[1] ? lo : e->slew_ref[1];
                        /* the miss only lifts the opening slew, never the ordinary one */
                        if (open_win && qp_led > qp_lim && rfm_open_miss(e, L_cplx, L_wanted, shared))
                            qp_lim = qp_led;
                        if (e->rfm_rec_jump && qp_led > qp_lim)
                            qp_lim = qp_led;
                        e->rfm_rec_jump = 0;
                    }
                    if (!first) en.slew_mv = (float)(qp_lim - e->slew_ref[1]);
                    e->slew_ref[1] = qp_lim;
                    e->slew_set[1] = 1;
                    qp = qp_lim + fb;
                }
                /* the opening I is coded at the ledger's opening prior plus
 * its own DC; frame_qp takes 3 off every I, so hand it the opening plus 3. */
                if (type == 0 && first) qp += 3.0 - (e->rfm_open_fb ? e->rfm_open_ioff : 0.0);
                /* held at the rate control's own QP bounds: this anchor and
                 * the B frames coded on its base (the refit's runs) */
                e->rt_pin_base = qp < 1 || qp > 51;
                if (qp < 1) qp = 1;
                if (qp > 51) qp = 51;
                e->abr_qp = qp;
                qp += dc;
                /* a dark opening I codes at 15 or above on every route (it
 * codes three under this); CBR keeps its opening */
                if (type == 0 && first && !e->vbv_cbr && rf2_dark(e) && qp < 18.0) qp = 18.0;
                if (qp < 1) qp = 1;
                if (qp > 51) qp = 51;
                e->qp = qp_bound(e, (int)lround(qp));
                e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
            }
        } else {
            double open_qp = -1.0;
            if (type == 0 && !e->bm_abr.meas[0] && e->abr_cum_actual <= 0 && np == 0) {
                /* The per-frame models' opening: the I scale and the rf
 * ledger are set so the opening I frame is decided at oq (frame_qp then
 * takes its I offset off). Neither model has a measurement yet. The
 * default model opens at the intra fit plus open_ioff (4, swept 2..6 on
 * the ABR band at --bframes 0 --rc-lookahead 0: 2 and 3 left bus, ducks
 * and park_joy above the old seed, 5 and 6 touchdown; 4 is the only value
 * with no clip above it). The rf model opens at a fixed prior, open_ip0
 * (28, swept 25..30 with the fit blended in at 0, 0.3 and 0.5: with no
 * lookahead its per-frame complexity cannot tell a static scene from a
 * busy one, the intra fit misses akiyo by 9 QP, and every blend left some
 * clip above the old opening while 28 left none). */
                double oq = e->abr_rf ? e->rck.open_ip0 : rfm_open_intra_qp(e, C) + e->rck.open_ioff;
                scale = e->abr_target_bpf * pow(2.0, (oq - 12.0) / 6.0) / (rceq > 0 ? rceq : 1.0);
                e->bm_abr.k[0] = scale;
                e->bm_abr.have[0] = 1;
                /* The rf ledger is in the P domain (bits x qscale over the
 * blurred P complexity), which the opening I's intra cost says nothing
 * about -- a black opening frame has C ~ 1, and a ledger seeded from it
 * coded sintel 90% under its target -- so it opens on one frame of
 * open_rfs x sqrt(mbs) (30: swept 20 / 30 / 50 / 90 on the band at
 * --abr-model rf; 30 is the only value with every clip ahead of the old
 * model, 90, the converged P scale, loses up to 2%). */
                e->rfm_work = e->rck.open_rfs * sqrt((double)(e->width_in_mbs * e->height_in_mbs));
                e->rfm_owed = e->abr_target_bpf;
                open_qp = oq;
            }
            double qscale = scale * rceq / target;
            double qp = 12.0 + 6.0 * log2(qscale);
            int anch = 0;
            if (e->abr_rf) {
                /* The rate factor runs on the blurred complexity, a decayed
 * mean (rck.blur_decay per P/B frame), not the raw per-frame value.
 * I frames are excluded because our I complexity is full-res intra
 * SATD, a different domain from the lowres cme the P/B path uses. */
                if (type != 0) {
                    double d = e->rck.blur_decay;
                    e->blur_csum = d * e->blur_csum + C;
                    e->blur_cwt = d * e->blur_cwt + 1.0;
                }
                if (type != 0 && e->blur_cwt > 0)
                    rceq = pow(e->blur_csum / e->blur_cwt, 1.0 - abr_qcomp_env());
                /* The self-normalising rate factor. In-flight frames owe
 * their target on the owed side; their work is the current mean,
 * which is what the model would predict for them anyway. The
 * feedback carries the rest of the in-flight error, exactly as err
 * already measures it. */
                double n_done = e->rfm_owed / e->abr_target_bpf;
                double wanted = e->rfm_owed + np * e->abr_target_bpf;
                double work = e->rfm_work;
                if (np > 0 && n_done > 0) work += np * (e->rfm_work / n_done);
                double rf = wanted / (work > 0 ? work : 1.0);
                double q = rceq / (rf > 0 ? rf : 1.0);
                double qp_eq = 12.0 + 6.0 * log2(q > 0 ? q : 1e-9);
                double fb = rfm_feedback_qp(e, err, rfm_window(e, wanted));
                /* The per-type slew. WITHOUT IT the rate factor runs away on
 * content whose complexity signal legitimately collapses: sintel
 * opens on near-black frames with C ~ 1, so the work stops growing
 * while the owed bits grow linearly and the QP goes negative within
 * fourteen frames. Per type, because I, P and B complexities live in
 * different domains here. */
                /* after a live retarget the references may be negative and still set */
                int slew_have = e->rt_done ? e->slew_set[type] : e->slew_ref[type] >= 0;
                double qp_lim = slew_have ? rfm_slew_qp(e, qp_eq, e->slew_ref[type], e->rck.pf_slew) : qp_eq;
                e->slew_ref[type] = qp_lim;
                e->slew_set[type] = 1;
                qp = qp_lim + fb;
                /* I and B do not run the equation at all: I takes the
 * decayed P track, B the mean of the last two reference QPs.
 * frame_qp's cascade (I -3, B +1..4) is applied on top, the
 * shape the --ipratio / --pbratio offsets describe. */
                int itrk_have = e->rt_done ? e->rck.itrk_decay > 0.0 && e->itrk_wt > 0.0 : rfm_itrk_qp(e) > 0;
                int ref0 = e->rt_done ? e->last_ref_n > 0 : e->last_ref_qp[0] >= 0;
                int ref1 = e->rt_done ? e->last_ref_n > 1 : e->last_ref_qp[1] >= 0;
                if (type == 0 && e->last_anchor_type != 0 && e->abr_cum_actual > 0 && itrk_have) {
                    qp = rfm_itrk_qp(e);
                    anch = 1;
                } else if (type == 2 && ref0) {
                    double r0 = e->last_ref_qp[0];
                    double r1 = ref1 ? e->last_ref_qp[1] : r0;
                    qp = (r0 + r1) / 2.0;
                    anch = 1;
                }
                if (open_qp > 0) {
                    /* The opening, as decided above, and the slew reference of
 * every type: a P frame's first equation reads the opening I's bits
 * against one frame of seed and is as unreliable as the seed. */
                    qp = open_qp;
                    for (int t = 0; t < 3; t++) { e->slew_ref[t] = open_qp; e->slew_set[t] = 1; }
                }
            }
            if (!anch && (e->abr_cum_actual > 0 || np > 0)) {  /* swing limit after frame 1 */
                /* Warm-up guard: while this TYPE's model is uncalibrated (the
 * burst lag decides a whole mini-GOP before its first actual
 * lands), halve the downward swing -- a 2x seed error is 6 QP
 * and the failure mode is overspend, not starvation. Rising
 * keeps the full swing. */
                qp = rcstep_qp(qp, e->abr_qp - (e->bm_abr.meas[type] ? 4 : 2), e->abr_qp + 4);
            }
            if (qp < 1) qp = 1;
            if (qp > 51) qp = 51;
            e->abr_qp = qp;
            e->qp = (int)lround(qp);
            e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
        }
        en.rceq = rceq;
        abr_scale_used = scale;
    } else if (e->tp_pass >= 2) {
        e->tp_resv_cur = 0.0;                   /* past the last record: none */
        e->tp_spare = -1.0;
        if (e->tp_idx < e->tp_n) {
            int idx = e->tp_idx++;
            e->tp_resv_cur = e->tp_resv ? e->tp_resv[idx + 1] : 0.0;
            e->tp_slack_cur = e->tp_slack ? e->tp_slack[idx + 1] : 0.0;
            struct tp_stat *s = &e->tp_stats[idx];
            double scaleterm = (s->bits + 1) * pow(2.0, (s->qp - 12) / 6.0);
            en.cq = pow(scaleterm, e->crf_qcomp);
            double qp;
            if (e->tp_plan_on && e->tp_q) {
                /* Same virtual ledger the ABR branch uses: committed bits plus
 * the in-flight predictions, so a decide under lag sees the
 * frames its own burst has already claimed. The PLAN is not
 * lagged -- it is a function of the stats file alone -- so only
 * the bounded correction moves, and it moves identically at
 * every thread count because pend_pred is a decide-order fact. */
                qp = tp_qscale2qp(tp_plan_qscale(e, idx, e->tp_actual, pend_pred, pend_lo));
                en.tp_rec = idx;
                /* what this frame may spend, its plan included, and leave the
                 * frames after it theirs */
                e->tp_spare = e->tp_target - e->tp_actual - pend_pred - e->tp_framing
                            - (e->tp_ebits[e->tp_n] - e->tp_ebits[idx + 1]);
                if (e->tp_spare < 0.0) e->tp_spare = 0.0;
            } else {
                /* The plan-less 2-pass share against the virtual remainder: in-flight frames
 * have already claimed their predicted bits + cq share. */
                double remcq = e->tp_rem_cq - pend_cq;
                double t = (e->tp_rem_target - pend_pred) * en.cq
                         / (remcq > 1 ? remcq : 1);
                if (t < 1) t = 1;
                qp = 12.0 + 6.0 * log2(scaleterm / t);
            }
            if (qp < 1) qp = 1;
            if (qp > 51) qp = 51;
            e->qp = (int)lround(qp);
            e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
            tp_scaleterm = scaleterm;
            tp_have = 1;
        } else
            e->tp_past++;
    } else if (e->tp_pass == 0 && e->crf_on) {
        /* CRF+VBV rides rcp too (the VBV virtual buffer needs the FIFO): the
 * serial CRF decision on the arrival-captured Cme -- the same signal
 * the serial head feeds it (a no-op for B frames, which inherit the
 * anchor base + cascade, including any prior VBV clip -- the serial
 * compounding). Pure CRF without VBV never sets rcp_on. */
        if (type != 2) e->crf_dc = RCR_VAL(e->rcr, RCR_CRFDC, crf_frame_dc(e, src));
        rc_set_qp_crf(e, C, type);
    }
    /* else pass 1 / CQP: e->qp is the fixed base */
    /* a pass 1 under a VBV runs as capped ABR, but never finer than the fixed
     * pass-1 QP: under it the records priced cheap frames dear and pass 2
     * coded them coarser */
    if (e->tp_pass == 1 && e->abr_on && e->qp < Y264_TP_P1_QP) {
        e->qp = Y264_TP_P1_QP;
        e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
    }
    if (e->vbv_on && type == 2 && (!e->rcp_vbv_tight || e->rcp_vbv_bstight)
        && e->bm_rvbv.have[2]) {
        /* Extrapolation guard: a pipelined B decides before any of its
 * burst's actuals land, and the bits model under-predicts savagely
 * below its calibrated QP regime (static content: skip-all frames
 * calibrate the scale at high QP; an ABR ladder chasing a full
 * buffer then dives 4 QP per DECIDE -- per frame serially, but per
 * burst-slot here -- and the first actual lands a 40x overshoot).
 * Floor the flying decide at calqp - QPD; the next anchor re-syncs
 * on actuals and the serial equations take it from there. Tight
 * bursts have per-frame actuals (the serial schedule) -- no floor. */
        int lo = rcbm_qp_floor(&e->bm_rvbv, 2, VBV_QPD);
        if (e->qp < lo) {
            e->qp = lo > 51 ? 51 : lo;
            e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
        }
    }
    if (e->vbv_on)
        rcp_vbv_clip(e, Cv, type, is_ref);
    /* the floor holds after the clip too: a pass 1 with its cap at the
     * target is CBR, whose clip spends a full buffer by lowering the QP */
    if (e->tp_pass == 1 && e->abr_on && e->qp < Y264_TP_P1_QP) {
        e->qp = Y264_TP_P1_QP;
        e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
    }
    /* The coded QP and the model predictions at it, AFTER any VBV clip (for
 * non-VBV modes nothing ran between: identical values to the pre-VBV
 * ordering). */
    en.fqp = frame_qp(e, type, is_ref);
    /* pinned: the coded QP sits on a bound, the encode's or a live event's,
     * after every offset (zone, B cascade), or the base it came from was
     * clamped */
    en.pin = (int8_t)(e->rt_pin_base || en.fqp <= en.qlo || en.fqp >= en.qhi);
    if (e->abr_on)
        en.pred = abr_scale_used * en.rceq / pow(2.0, (en.fqp - 12) / 6.0);
    else if (en.tp_rec >= 0)
        en.pred = tp_bits_at(e, en.tp_rec, pow(2.0, (en.fqp - 12) / 6.0));
    else if (tp_have)
        en.pred = tp_scaleterm / pow(2.0, (en.fqp - 12) / 6.0);
    if (e->vbv_on) {
        double vs = rcp_vbv_scale_eff(e, type);
        en.vcplx = Cv;
        en.icost = e->vseg.icost;
        en.crf_qp = e->crf_pre_qp;
        en.vpred = vs > 0.0 ? vs * Cv / pow(2.0, (en.fqp - 12) / 6.0) : 0.0;
        en.tight = (int8_t)(e->rcp_vbv_tight ? 1 : 0);
    }
    en.base_qp = e->qp;
    en.casc = frame_casc(e, type, is_ref);
    /* A B frame codes on its anchor's base, DC included, so it is credited
 * in the same DC-free domain as the anchor. */
    en.dcq = abr_dc_on(e) ? e->crf_dc : 0.0;
    en.acc_qp = e->qp - en.dcq;
    if (e->abr_rf2 && type == 0) {
        /* An I is credited at its own coded QP (three below the P base),
 * not at the P base current at its decide. That under-credits intra bits
 * by the I/P ratio and so biases the loop toward spending on cut-heavy
 * content: +1..4% closer to target and -0.8..-1.6% BD on
 * foreman/bus/stefan/samsung. */
        en.acc_qp = en.fqp - en.dcq;
    }
    en.seq = atomic_fetch_add_explicit(&e->rcp_seq, 1, memory_order_relaxed) + 1;
    if (type != 2) {
        for (int k = Y264_STAIR_K - 1; k > 0; k--)
            e->rcp_anchor_hist[k] = e->rcp_anchor_hist[k - 1];
        e->rcp_anchor_hist[0] = e->rcp_anchor_seq;  /* the one now displaced */
        e->rcp_anchor_seq = en.seq;
    }
    if (e->rcp_n < RCP_MAX) {                   /* bounded by the launch drain */
        e->rcp[(e->rcp_head + e->rcp_n) % RCP_MAX] = en;
        e->rcp_n++;
    }
    rcp_pop_ready(e);
    ctl_rc_snapshot(e);
}

/* The emit-head hook: either a fresh decision, or -- when a bailed parallel
 * prep hands an already-decided frame back to the serial path -- consume the
 * pre-pushed entry and restore its base QP (the sibling's decide may have
 * moved e->qp since). */
void rcp_head(yah264_encoder_t *e, int type, int is_ref,
                     pixel *const src[3])
{
    if (e->rcp_predecided > 0) {
        int back = e->rcp_n - e->rcp_predecided;
        if (back < 0) {                     /* a push was dropped on a full ring */
            back = 0;
        }
        int idx = (e->rcp_head + back) % RCP_MAX;
        e->rcp_predecided--;
        e->qp = e->rcp[idx].base_qp;
        e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
        return;
    }
    rcp_decide(e, type, is_ref, src);
}

/* The weight one pass-1 stats record contributes to the pass-2 allocation: the
 * QP-invariant coding cost, complexity-compressed. Exported because a caller
 * that splits a stats file along GOP boundaries has to size each GOP's budget
 * with the encoder's own formula -- a copy of it in the CLI would drift the
 * first time qcomp or the cost model moved, and the symptom (a slow rate drift
 * between the passes) would look like a rate-control bug rather than a stale
 * constant. Must stay in step with the tp_sum_cq accumulation in
 * yah264_encoder_open and with the 2-pass decide. */
double yah264_2pass_stat_weight(double bits, int qp)
{
    return pow((bits + 1) * pow(2.0, (qp - 12) / 6.0), Y264_TP_QCOMP);
}

/* --- Offline pass-2 plan ------------------------------------------------------
 * The second-pass planner over whatever slice of records this
 * encoder instance was handed -- the whole stream serially, one GOP's section
 * under the threaded splitter. Both cases are the same problem: turn N
 * measured per-frame complexities into N qscales whose modelled bits sum to
 * one budget.
 *
 * The greedy loop this replaces gave frame i a share of the budget still
 * unspent, proportional to cost^qcomp, and inverted it to a QP. That is a
 * correct-looking allocator with two holes, both measured on samsung_720p:
 *
 * - NO FRAME-TYPE RELATION. cost^qcomp is monotone in cost, and a B frame's
 * cost is small, so B frames won the auction and the I frame lost it: the
 * planned QPs came out I 32 / P 27 / B 21, exactly upside down. The fix is
 * not to let the curve decide this at all: the type shaping below
 * PLACES the I and B qscales as fixed ratios off the P qscale
 * (--ipratio, --pbratio), and the complexity term only moves the P frames.
 * - NO BOUND. Spending against a remaining budget is a closed loop with unit
 * gain and a biased plant: every frame that overshoots its model takes the
 * overshoot out of the frames after it. B frames overshot ~2x (dropping a
 * B from QP 28 to 21 buys far more bits than the 1/qscale model predicts,
 * because it un-skips blocks), so the tail hit the QP 51 rail. This plan
 * solves the whole curve OFFLINE against a single rate factor and lets runtime
 * feedback move it only within a clip3(0.5, 2) band.
 *
 * Kept from the current code: the complexity domain. `cost` here is
 * (bits+1) * qscale_of_pass1, the QP-invariant coding cost. Pass 1 records
 * one bits total per frame, so texture, motion and header bits are lumped.
 * Because bits ~ cost/qscale and qscale ~ cost^(1-qcomp), the implied bits still go as cost^qcomp, so the
 * per-GOP budget split in the CLI keeps using yah264_2pass_stat_weight and
 * stays in step with this. */

static double tp_qp2qscale(double qp)  { return pow(2.0, (qp - 12.0) / 6.0); }

/* A frame the low-evidence floor holds (tp_floor_plan): pass 1 coded it at
 * under TP_LOBITS a macroblock, in a plan the floor engaged on. */
static int tp_floor_bound(const yah264_encoder_t *e, int i)
{
    return e->tp_qlo && e->tp_qlo[i] > 0;
}

/* ...and it has texture, so its bits say something about the quantiser. A
 * black frame costs nothing at any QP and would only ever ask for more. */
static int tp_floor_content(const yah264_encoder_t *e, int i)
{
    return tp_floor_bound(e, i)
        && e->tp_stats[i].cplx >= (double)e->width_in_mbs * e->height_in_mbs;
}

/* a frame pass 1 coded under TP_LOBITS a macroblock, with texture, in a plan
 * the floor left off: its bits say as little about a finer quantiser as a
 * floored frame's, but nothing holds it */
static int tp_unfloored_content(const yah264_encoder_t *e, int i)
{
    double mbs = (double)e->width_in_mbs * e->height_in_mbs;
    return !e->tp_qlo && e->tp_stats[i].bits < TP_LOBITS * mbs && e->tp_stats[i].cplx >= mbs;
}

double tp_qscale2qp(double q)   { return 12.0 + 6.0 * log2(q); }

/* Modelled bits for record i at qscale q: the model the greedy loop used,
 * bits strictly inverse to qscale. */
double tp_bits_at(const yah264_encoder_t *e, int i, double q)
{
    if (q < 0.1) q = 0.1;
    return e->tp_cost[i] / q;
}

/* The plan's shape constants. Each was picked by a sweep on the two-pass band
 * (scripts/tp_band.py: twelve 120-frame clips at five rates each, plus the
 * LONG=1 set of 260-480-frame multi-GOP clips), against the planner this one
 * replaced:
 *
 * TP_IWIN 8: P frames averaged for an I frame's level. Swept 2/4/8/16/all;
 * 8 read best on the long set (median -0.27% BD-VMAF-NEG, all -0.14%)
 * and held the short set (median -0.15%, worst +0.38% inside its null).
 * 2 and 4 swung foreman +0.63% the wrong way.
 * TP_BLUR_SIGMA 0.5: gaussian sigma in frames per unit of --cplxblur, so the
 * default 20 is sigma 10. Swept 0.25/0.5/0.75/1.0; 0.75 and 1.0 helped
 * sintel by 1.1-1.6% and cost akiyo 0.1-0.8%, 0.25 lost on most clips.
 * TP_CWARM 4: accounted frames before the measured model bias engages. */
#define TP_IWIN       8
#define TP_BLUR_SIGMA 0.5
#define TP_CWARM      4
#define TP_LOFAR      12.0
#define TP_LODEPTH    15.0
#define TP_LOSHARE    0.3
#define TP_LOWARM     2
#define TP_LOHI       8.0
#define TP_LOSLEW     6.0
#define TP_UFAR       4.0
#define TP_UPROBE     4.0

/* Frame-type shaping. The complexity curve decides the P frames; the I and B
 * frames are placed relative to them, because a frame's own coding cost does
 * not say how much the frames that predict from it gain from its quality:
 *
 * - P: the curve's qscale, held within --qpstep of the previous P.
 * - I: the mean QP of the P frames that FOLLOW it (the frames it feeds), over
 * at most TP_IWIN of them and never past the next I, divided by --ipratio
 * in the qscale domain. With no P after it in this slice the I looks back
 * at the P frames before it; with none at all it takes the seed level.
 * - B: the qscale of the first I or P coded AFTER it, in P terms (an I is
 * multiplied back up by --ipratio), times --pbratio for a B nobody
 * references; a B kept as a reference stays at that level, since the
 * frames after it are built on it. A B with no anchor after it in the
 * slice (the slice tail) takes the anchor before it. Taking the next
 * anchor rather than the B's own later reference was a sweep result: on
 * sintel_720p, which brightens through a fade, the band read +0.24%
 * BD-VMAF-NEG against the old planner where the B's own reference read
 * +2.66%; the geometric mean of both references read worse than either.
 * Pricing a reference B at pbratio^0.25 or ^0.5 read +0.1% and +0.55%.
 *
 * Forward in coding order, in three sweeps (P, then I, then B) so every input
 * a frame reads is final first. Under the threaded splitter each GOP section
 * starts with its I frame and holds the P frames that follow it, so the I sees
 * the window a serial run would give it. */
static void tp_shape_types(const yah264_encoder_t *e, double *q, double seed_q,
                           double lstep)
{
    int n = e->tp_n;
    const struct tp_stat *s = e->tp_stats;

    double prev = 0;
    for (int i = 0; i < n; i++) {
        if (s[i].type != 1) continue;
        if (e->tp_qlo && q[i] < e->tp_qlo[i]) q[i] = e->tp_qlo[i];
        if (prev > 0) q[i] = rcstep_qscale(q[i], prev, lstep, 0, 0);
        prev = q[i];
    }

    for (int i = 0; i < n; i++) {
        if (s[i].type != 0) continue;
        double acc = 0;
        int cnt = 0;
        for (int j = i + 1; j < n && s[j].type != 0 && cnt < TP_IWIN; j++)
            if (s[j].type == 1) { acc += tp_qscale2qp(q[j]); cnt++; }
        int ahead = cnt;
        for (int j = i - 1; !ahead && j >= 0 && cnt < TP_IWIN; j--)
            if (s[j].type == 1) { acc += tp_qscale2qp(q[j]); cnt++; }
        double pq = cnt ? tp_qp2qscale(acc / cnt) : seed_q;
        if (pq > 0) q[i] = pq / e->tp_ipf;
    }

    int last = -1, next = 0;
    for (int i = 0; i < n; i++) {
        if (s[i].type != 2) { last = i; continue; }
        if (next <= i)
            for (next = i + 1; next < n && s[next].type == 2; next++) ;
        int a = next < n ? next : last;
        if (a >= 0)
            q[i] = s[a].type == 0 ? q[a] * e->tp_ipf : q[a];
        if (!s[i].is_ref)
            q[i] *= e->tp_pbf;
    }
}

/* One evaluation of the curve at rate factor rf: fill q[] and return the
 * modelled bits of the slice. */
static double tp_solve(yah264_encoder_t *e, double rf, const double *cplx,
                       double *q, double seed_cost)
{
    int n = e->tp_n;
    double icomp = 1.0 - e->crf_qcomp;
    double qmin = tp_qp2qscale(e->qp_min < 1 ? 1 : e->qp_min), qmax = tp_qp2qscale(e->qp_max);
    double lstep = pow(2.0, e->qp_step / 6.0);   /* --qpstep, default 4 */

    for (int i = 0; i < n; i++)
        q[i] = pow(cplx[i], icomp) / rf;
    tp_shape_types(e, q, seed_cost > 0 ? pow(seed_cost, icomp) / rf : 0, lstep);

    double bits = 0;
    for (int i = 0; i < n; i++) {
        if (q[i] < qmin) q[i] = qmin;
        if (q[i] > qmax) q[i] = qmax;
        bits += tp_bits_at(e, i, q[i]);
    }
    return bits;
}

static int tp_cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Complexity blur (--cplxblur). A gaussian of sigma cplxblur * TP_BLUR_SIGMA
 * frames over neighbouring costs, so the P curve follows the content's trend
 * rather than each frame's noise; blurring costs rather than quantisers keeps
 * one cheap frame from dragging a complex neighbour's quantiser down with it.
 * Only P frames are written (I and B quantisers are placed off the P frames).
 * They read P and B neighbours as they are and I frames at half weight,
 * with the I cost pulled halfway toward the P level. P alone read +7.6% on
 * sintel_720p and +1.8% on samsung_720p (three of every four frames are B,
 * so they carry most of the trend). Leaving the I frames out left samsung,
 * whose cuts each open an I, at +0.15 to +1.24%; taking them in raw at full
 * weight lifted the P frames after a lone opening I on akiyo and mobile
 * (+0.4 to +1.0%). Swept: I weight 0 / 0.1 / 0.25 / 0.5 / 1 and the pull
 * toward P 0 / 0.3 / 0.5 / 1; the two leaders (weight 0.5 raw, and weight
 * 0.5 pulled 0.5) were then read at seven ladder positions, 0.8x to 1.2x,
 * and the pulled one had every clip's mean at or below zero (akiyo 300
 * frames -0.45% against +0.13% raw). Pulling all the way to P (or
 * normalising B too) lost samsung's gain, and normalising every type read
 * +6.4% on sintel. Stopping the window at an I frame (a cut) read +0.5 to
 * +1.0% on samsung. The window ends at 3 sigma, where a weight is under
 * 1.2% of the centre's. */
static void tp_blur_cost(const yah264_encoder_t *e, double *cplx, double sigma)
{
    int n = e->tp_n;
    const struct tp_stat *s = e->tp_stats;
    memcpy(cplx, e->tp_cost, (size_t)n * sizeof(*cplx));
    if (sigma <= 0)
        return;
    int half = (int)ceil(3.0 * sigma);
    double inv = 1.0 / (2.0 * sigma * sigma);
    /* An I frame's cost enters at half weight and pulled halfway (in log
 * terms) toward the slice's P level: fi is the square root of the
 * geometric-mean P cost over the geometric-mean I cost. */
    double fi = 1.0;
    {
        double sp = 0, si = 0; int np = 0, ni = 0;
        for (int i = 0; i < n; i++) {
            if (s[i].type == 1) { sp += log(e->tp_cost[i]); np++; }
            if (s[i].type == 0) { si += log(e->tp_cost[i]); ni++; }
        }
        if (np && ni) fi = exp(0.5 * (sp / np - si / ni));
    }
    for (int i = 0; i < n; i++) {
        if (s[i].type != 1) continue;
        double acc = 0, wsum = 0;
        int lo = i - half < 0 ? 0 : i - half, hi = i + half >= n ? n - 1 : i + half;
        for (int k = lo; k <= hi; k++) {
            double w = exp(-(double)(k - i) * (k - i) * inv) * (s[k].type == 0 ? 0.5 : 1.0);
            acc += e->tp_cost[k] * (s[k].type == 0 ? fi : 1.0) * w;
            wsum += w;
        }
        cplx[i] = acc / wsum;
    }
}

static double tp_bisect(yah264_encoder_t *e, const double *cplx, double seed, double step_mult)
{
    double rf = 0;
    for (double step = 1e4 * step_mult; step > 1e-7 * step_mult; step *= 0.5) {
        rf += step;
        if (tp_solve(e, rf, cplx, e->tp_q, seed) > e->tp_target)
            rf -= step;
    }
    if (rf <= 0) rf = step_mult > 0 ? step_mult : 1.0;
    tp_solve(e, rf, cplx, e->tp_q, seed);
    return rf;
}

/* The low-evidence floor. A frame pass 1 coded at under TP_LOBITS a
 * macroblock is nearly all skip: its texture sits under the pass-1 quantiser,
 * so its cost says nothing about what a finer one would spend, and the
 * 1/qscale model extrapolates it to almost nothing. Grain quantised away at
 * QP 26 plans QP 1-6 and then codes the grain: pqdark8 (640x360, 24 frames)
 * at -B 500 landed 4893 kbit/s, sintel's black-then-fade opening at -B 800
 * +167%. The floor engages when textured frames of this kind that the plan
 * puts more than TP_LOFAR QP under their pass-1 QP carry over TP_LOSHARE of
 * the non-I planned bits (an I frame's planned bits would hide them: dark
 * grain over 120 frames read under the share with the I in it), or make up
 * over TP_LOSHARE of the non-I frames. The count is needed beside the bits:
 * the model prices these frames at almost nothing, so next to detailed
 * frames their planned share is tiny however many there are (72 grain
 * frames beside 72 of a detailed clip read 1% of the bits), and grain that
 * followed the detail overshot by 90%. The P frames
 * are then held at most TP_LODEPTH under their pass-1 QP and the plan is
 * re-solved; I and B frames follow through the type shaping. Every corpus
 * ladder rung but sintel's two highest leaves it off, as does an
 * all-black clip, which has no textured frames. It does engage on
 * sintel's opening fade at those two rungs, and on static content at rates
 * well above its ladder (akiyo at 1.5-4 Mbit/s), where the plan puts the
 * near-skip frames furthest under pass 1. Both distances are the same at
 * every bit depth: they bound how far the plan extrapolates from pass 1's
 * own evidence, a ratio of quantiser steps the depth doesn't change. */
static void tp_floor_plan(yah264_encoder_t *e, const double *cplx, double seed, double step_mult)
{
    int n = e->tp_n;
    double lim = TP_LOBITS * e->width_in_mbs * e->height_in_mbs;
    double tex = (double)e->width_in_mbs * e->height_in_mbs;
    double lo = 0, all = 0;
    int nlo = 0, nall = 0;
    for (int i = 0; i < n; i++) {
        if (e->tp_stats[i].type == 0)
            continue;
        double b = tp_bits_at(e, i, e->tp_q[i]);
        all += b;
        nall++;
        if (e->tp_stats[i].bits < lim && e->tp_stats[i].cplx >= tex
            && e->tp_q[i] < e->tp_qrec[i] * pow(2.0, -TP_LOFAR / 6.0)) {
            lo += b;
            nlo++;
        }
    }
    if (!(lo > TP_LOSHARE * all) && !(nlo > TP_LOSHARE * nall))
        return;
    e->tp_qlo = malloc((size_t)n * sizeof(*e->tp_qlo));
    e->tp_elo = malloc((size_t)(n + 1) * sizeof(*e->tp_elo));
    e->tp_elo3 = malloc((size_t)3 * (n + 1) * sizeof(*e->tp_elo3));
    if (!e->tp_qlo || !e->tp_elo || !e->tp_elo3) {
        free(e->tp_qlo); free(e->tp_elo); free(e->tp_elo3);
        e->tp_qlo = e->tp_elo = e->tp_elo3 = NULL;
        return;
    }
    for (int i = 0; i < n; i++)
        e->tp_qlo[i] = e->tp_stats[i].bits < lim ? e->tp_qrec[i] * pow(2.0, -TP_LODEPTH / 6.0) : 0.0;
    tp_bisect(e, cplx, seed, step_mult);
    e->tp_elo[0] = 0;
    for (int i = 0; i < n; i++)
        e->tp_elo[i + 1] = e->tp_elo[i] + (tp_floor_bound(e, i) ? tp_bits_at(e, i, e->tp_q[i]) : 0.0);
    for (int t = 0; t < 3; t++) {
        double *c = e->tp_elo3 + t * (n + 1);
        c[0] = 0;
        for (int i = 0; i < n; i++)
            c[i + 1] = c[i] + (tp_floor_bound(e, i) && e->tp_stats[i].type == t
                               ? tp_bits_at(e, i, e->tp_q[i]) : 0.0);
    }
}

/* a record's bits at QP 51, at 8 QP a halving and a margin, as the --nal-hrd
 * reserve prices them: the 1/qscale law priced bbb's IDR at a third of it */
static double tp_bits51(double bits, int qp)
{
    return 1.1 * (bits + 1.0) * pow(2.0, (qp - 51) / 8.0);
}

/* under a VBV, the occupancy each record needs for it and every record after
 * it to fit at QP 51, walked back from the next GOP's key (the splitter
 * appends it): a frame that leaves less leaves the next one no QP that fits */
static void tp_build_reserve(yah264_encoder_t *e)
{
    int n = e->tp_n;
    if (!e->vbv_on || e->vbv.size <= 0.0)
        return;
    e->tp_resv = malloc((size_t)(n + 1) * sizeof(*e->tp_resv));
    if (!e->tp_resv)
        return;
    double r = 0.0;
    for (int k = e->tp_n_next - 1; k >= 0; k--) {
        double need = r - e->vbv.rate;
        r = tp_bits51(e->tp_next[k].bits, e->tp_next[k].qp) + (need > 0.0 ? need : 0.0);
    }
    /* the next key at its planned size, which the splitter names: at QP 51 a
     * still image's key costs almost nothing, and the frames before it would
     * spend the buffer it needs */
    if (e->tp_key > r)
        r = e->tp_key;
    e->tp_resv[n] = r < e->vbv.size ? r : e->vbv.size;
    e->tp_slack = malloc((size_t)(n + 1) * sizeof(*e->tp_slack));
    if (e->tp_slack) {
        e->tp_slack[n] = 0.0;
        for (int i = n - 1; i >= 0; i--)
            e->tp_slack[i] = e->tp_slack[i + 1] + e->vbv.rate
                           - tp_bits51(e->tp_stats[i].bits, e->tp_stats[i].qp);
    }
    for (int i = n - 1; i >= 0; i--) {
        double need = e->tp_resv[i + 1] - e->vbv.rate;
        r = tp_bits51(e->tp_stats[i].bits, e->tp_stats[i].qp) + (need > 0.0 ? need : 0.0);
        e->tp_resv[i] = r < e->vbv.size ? r : e->vbv.size;
    }
}

/* Build the plan. Called once at open, on the API thread, after the records
 * are read. Deterministic function of (records, target, gates) alone -- no
 * thread count, no clock, no coding state -- which is what keeps the threaded
 * splitter's output reproducible. */
void tp_build_plan(yah264_encoder_t *e)
{
    int n = e->tp_n;
    if (n <= 0 || e->tp_target <= 0)
        return;

    e->tp_cost   = malloc((size_t)n * sizeof(*e->tp_cost));
    e->tp_qrec   = malloc((size_t)n * sizeof(*e->tp_qrec));
    e->tp_q      = malloc((size_t)n * sizeof(*e->tp_q));
    e->tp_ebits  = malloc((size_t)(n + 1) * sizeof(*e->tp_ebits));
    double *cplx    = malloc((size_t)n * sizeof(double));
    double *pcost   = malloc((size_t)n * sizeof(double));
    if (!e->tp_cost || !e->tp_qrec || !e->tp_q || !e->tp_ebits || !cplx || !pcost) {
        free(cplx); free(pcost);
        free(e->tp_cost); free(e->tp_qrec); free(e->tp_q); free(e->tp_ebits);
        e->tp_cost = e->tp_qrec = e->tp_q = e->tp_ebits = NULL;
        e->tp_plan_on = 0;
        return;
    }

    for (int i = 0; i < n; i++) {
        e->tp_qrec[i] = tp_qp2qscale(e->tp_stats[i].qp);
        e->tp_cost[i] = (e->tp_stats[i].bits + 1.0) * e->tp_qrec[i];
    }

    tp_blur_cost(e, cplx, e->tp_cplxblur * TP_BLUR_SIGMA);

    /* The seed level: the median blurred P cost of this slice, from pass 1's
 * own records. It places an I frame that has no P frame anywhere in its
 * slice. Also swept as a starting reference for the first P's step
 * limit; that read the same or worse (sintel +0.17%), so the first P is
 * free. A slice with no P frames at all has no seed, and its I frames
 * keep their own curve value. */
    int np = 0;
    for (int i = 0; i < n; i++)
        if (e->tp_stats[i].type == 1) pcost[np++] = cplx[i];
    double seed = 0;
    if (np) {
        qsort(pcost, (size_t)np, sizeof(double), tp_cmp_dbl);
        seed = np & 1 ? pcost[np / 2] : 0.5 * (pcost[np / 2 - 1] + pcost[np / 2]);
    }

    /* Seed the bisection with the rate factor a flat scaling would need, so the
 * search range is content-independent. */
    double e1 = 1.0;
    for (int i = 0; i < n; i++)
        e1 += tp_bits_at(e, i, pow(cplx[i], 1.0 - e->crf_qcomp));
    double step_mult = e->tp_target / e1;

    tp_bisect(e, cplx, seed, step_mult);
    tp_floor_plan(e, cplx, seed, step_mult);

    e->tp_ebits[0] = 0;
    for (int i = 0; i < n; i++)
        e->tp_ebits[i + 1] = e->tp_ebits[i] + tp_bits_at(e, i, e->tp_q[i]);
    tp_build_reserve(e);

    /* the next key each record has ahead of it, at its planned size: in this
     * section's records where there is one, else the splitter's #key */
    e->tp_nkey = malloc((size_t)n * sizeof(*e->tp_nkey));
    if (e->tp_nkey) {
        double nk = e->tp_key;
        for (int i = n - 1; i >= 0; i--) {
            e->tp_nkey[i] = nk;
            if (e->tp_stats[i].type == 0)
                nk = tp_bits_at(e, i, e->tp_q[i]);
        }
    }

    free(cplx);
    free(pcost);
}


/* The budget correction may move at most TP_CSLEW QP lower per picture than
 * the last scale it applied; raising it is free. This bounds the correction,
 * not the QP: the plan under it still steps between picture types. Near a
 * section's end the last few pictures' modelled bits are a small divisor, and
 * a few kbit left over turned into a 6-QP drop on one picture. On grain that
 * pass 1 coded near skip, that drop crosses the point where the grain starts
 * to code: one field cost 350 kbit against a 1.5 Mbit budget (grain10 at 300
 * kbit/s under --tff, +24% on 120 frames), and progressive grain8 at --keyint
 * 48 read +4.4% without the bound and +1.5% with it. */
#define TP_CSLEW 2.0
static double tp_corr_slew(yah264_encoder_t *e, double s, double lo)
{
    double up = pow(2.0, TP_CSLEW / 6.0);
    if (e->tp_slast > 0.0 && s > e->tp_slast * up)
        s = e->tp_slast * up;
    /* a scale left by a hold at another bias may sit under this band */
    if (s < lo)
        s = lo;
    e->tp_slast = s;
    return s;
}

double tp_plan_qscale(yah264_encoder_t *e, int idx, double spent, double pend, const double pend_lo[3])
{
    double q = e->tp_q[idx];
    if (!e->tp_corr)
        return q;

    double n = (double)e->tp_n;

    /* The measured model bias: actual bits over MODELLED bits at the QPs those
 * frames were really coded at. 1.0 until enough frames have landed. */
    double k = (e->tp_nacc >= TP_CWARM && e->tp_kmod >= 1 && e->tp_kact > 0)
             ? e->tp_kact / e->tp_kmod : 1.0;

    if (e->tp_resolve) {
        /* Re-solve the WHOLE remaining curve against the budget still unspent,
 * every frame, and scale the plan by the single factor that closes it.
 *
 * This is not the greedy loop coming back. The greedy loop had no
 * shape: it re-derived each frame's target independently, so a frame
 * that overshot took the bits out of whichever frames happened to
 * follow. Here the SHAPE is the plan -- every remaining frame moves by
 * the same factor s, so the I/B relation and the complexity curve are
 * exactly preserved -- and only the overall level tracks the budget.
 *
 * It replaces two correction terms (a cumulative bias ratio and a
 * per-frame drift term), which both failed here for the same reason:
 * our bits model lumps texture, motion and header (pass 1 records one
 * total), so the bias is large -- 0.88 on stefan_cif -- and a
 * cumulative-average term chases it without ever arriving: the ratio walked 0.96 -> 0.88 over 90 frames while
 * the encode finished 4.3% under target. A global re-solve does not
 * have to converge, because it reads the remaining budget directly. */
        double rem_m = e->tp_ebits[e->tp_n] - e->tp_ebits[idx];
        /* What is left to spend, in STREAM bits. Two terms beyond the plain
 * ledger, both measured on 21-target scans (akiyo 44-64 kbit/s,
 * samsung, mobile, stefan, sintel, foreman):
 *
 * - framing. The target is a stream rate and `spent` is slice payload
 * only; start codes, NAL headers, parameter sets and SEI are a
 * near-constant ~6 bytes a frame, 3% of akiyo at
 * 52 kbit/s and the whole of its systematic overshoot. Charged as it
 * lands (tp_framing). Reserving the frames still to come at the
 * running mean overshot instead (akiyo 52k: +2.2% against -0.04%):
 * the mean carries the opening headers.
 * - the in-flight frames at the measured bias. `pend` is the plan
 * model's bits at their coded QP; the frames that have landed came
 * in at k times the model, so the in-flight ones are charged at k
 * too. Unscaled, the ledger held back bits it never spent: mobile
 * -1.4% and stefan -1.4% at the end of the clip.
 *
 * Also swept and refused: a band that narrows over the last 3-8
 * frames, and a gain that tapers toward the end. Each cut akiyo's
 * final-P overshoot but stranded budget elsewhere (mobile 0.6% ->
 * 1.4-2.9%, samsung low rates -1.8%). k itself is read only on
 * frames with content (tp_kact / tp_kmod, see the accounting). */
        double rem_t = e->tp_target - spent - k * pend - e->tp_framing;
        /* Under the floor, the floored frames are priced at their own measured
 * bias, in flight as well as still to come (at more than one thread
 * the in-flight ones otherwise read cheap until they land), per frame
 * type once that type has landed one, else at the pooled kl. Pooled, a
 * B frame pass 1 coded at a few bits a macroblock misses its model
 * far more than a P, and on a 24-frame fade the B frames' bias priced
 * the last P frames many times over and left a third of the target
 * unspent. Until
 * TP_LOWARM of them have landed their band only raises the QP; after
 * that it may lower it as far as TP_LOHI asks, so a high target can
 * walk well under the floor. An overspent ledger raises them to the
 * band's top. Each floored frame moves at most TP_LOSLEW QP from the
 * last floored frame of its type; unbounded, the first evidence opened
 * an 18-QP swing on grain. Frames the floor doesn't hold may also lower
 * the QP, as far as the plain band's 2: held to raising, detail coded
 * ahead of grain left bits it could use and the grain walked down to
 * spend them. They keep the floored frames' lower bound and are raised
 * with them on an overspent ledger, or a ledger the floored frames
 * overran went uncorrected for every other frame. */
        double rem_lo = e->tp_elo ? e->tp_elo[e->tp_n] - e->tp_elo[idx] : 0.0;
        if (rem_lo > 0) {
            int warm = e->tp_lcnt >= TP_LOWARM && e->tp_lmod >= 1 && e->tp_lact > 0;
            double kl = warm ? e->tp_lact / e->tp_lmod : 1.0;
            double rem_hi = rem_m - rem_lo;
            double plo = pend_lo[0] + pend_lo[1] + pend_lo[2];
            double rt = e->tp_target - spent - k * (pend - plo) - e->tp_framing;
            double eff = k * rem_hi;
            int n1 = e->tp_n + 1;
            for (int t = 0; t < 3; t++) {
                double kt = e->tp_lmod3[t] >= 1 && e->tp_lact3[t] > 0
                          ? e->tp_lact3[t] / e->tp_lmod3[t] : kl;
                rt -= kt * pend_lo[t];
                eff += kt * (e->tp_elo3[t * n1 + e->tp_n] - e->tp_elo3[t * n1 + idx]);
            }
            int bound = tp_floor_bound(e, idx);
            double kw = kl > k ? kl : k;
            double hi = warm ? TP_LOHI : 1.0;
            double lo = 0.5 / (kw > 1.0 ? (kw < 4.0 ? kw : 4.0) : 1.0);
            if (!bound)
                hi = 2.0;
            if (eff > 1 && rt > 1) {
                double s = rt / eff;
                if (s < lo) s = lo;
                if (s > hi) s = hi;
                q /= s;
            } else if (rt <= 1)
                q /= lo;
            int ty = e->tp_stats[idx].type;
            if (bound && e->tp_lastq[ty] > 0) {
                double sl = pow(2.0, TP_LOSLEW / 6.0);
                if (q < e->tp_lastq[ty] / sl) q = e->tp_lastq[ty] / sl;
                if (q > e->tp_lastq[ty] * sl) q = e->tp_lastq[ty] * sl;
            }
            double qa = tp_qp2qscale(1), qb = tp_qp2qscale(51);
            q = q < qa ? qa : q > qb ? qb : q;
            if (bound) e->tp_lastq[ty] = q;
            return q;
        }
        /* low-evidence frames the floor left off don't enter k. Once their
         * own bias, warm, has read TP_UFAR or more, the model doesn't reach
         * them, and the band widens by that bias too: on grain pass 1 coded
         * at 2 bits a macroblock the plan sat 9 QP under pass 1, short of
         * the floor's distance, a frame cost 100 times its model, and a band
         * held at k's 6 QP let the clip land at 70 times its target (grain10
         * at 300 kbit/s, 120 frames). It latches, because the frames then
         * coded near skip pull the running bias back down. The corpus cells
         * read it at 2 or under, so it engages on none of them. */
        if (e->tp_ucnt >= TP_LOWARM && e->tp_umod >= 1 && e->tp_uact >= TP_UFAR * e->tp_umod)
            e->tp_ufar = 1;
        double kw = k;
        if (e->tp_ufar && e->tp_uact > kw * e->tp_umod)
            kw = e->tp_uact / e->tp_umod;
        double lo = 0.5 / (kw > 1.0 ? (kw < 4.0 ? kw : 4.0) : 1.0);
        if (rem_m > 1 && rem_t > 1 && k > 0) {
            /* Bounded to [0.5, 2]: one frame moves at most 6 QP off plan on
 * the budget's say-so; near the last records rem_m goes to zero and
 * s would otherwise explode. Where the model UNDERprices the clip
 * (k > 1) the lower bound widens by k, up to 4: that part of the
 * move is a measured average over every landed frame, not one
 * frame's ask. In one fixed clamp, touchdown_420 at 31 Mbit/s
 * (k ~2.2) sat on the bound from the first GOP and finished at
 * +136%; widened it lands at +0.1%. Widening on the other side too
 * (k < 1) moved quality instead (sintel +2.9% BD), as did scaling
 * the budget term by an exponent 0.65-0.85: it cut akiyo's worst
 * error to 1.0-2.1% but read stefan +0.4-0.6% and sintel +2.8%. */
            double s = rem_t / (k * rem_m);
            if (s < lo) s = lo;
            if (s > 2.0) s = 2.0;
            q /= tp_corr_slew(e, s, lo);
        } else if (rem_t <= 1 && k > 0) {
            /* an overspent ledger holds the frames at the band's top, where
             * the correction tends as the budget runs out; left at the plan,
             * the frames after grain that cost many times its model coded
             * finer than the ones that overspent */
            q /= tp_corr_slew(e, lo, lo);
        }
        /* until TP_LOWARM low-evidence frames have landed, such a frame codes
         * no finer than TP_UPROBE QP under its pass-1 QP, so the first ones
         * measure their bias near the evidence. At the plan, the first grain
         * frame after the I cost 726 kbit of a 1.5 Mbit budget, and nothing
         * after it could land the clip. Once their bias has read TP_UFAR or
         * more (latched), the hold stays: the correction still prices the frames still to
         * come at k, so released, the next one went 6 QP under pass 1 and
         * cost a third of the budget (grain10 then black, 300 kbit/s, +29%). */
        if ((e->tp_ucnt < TP_LOWARM || e->tp_ufar) && tp_unfloored_content(e, idx)) {
            double qe = e->tp_qrec[idx] * pow(2.0, -TP_UPROBE / 6.0);
            if (q < qe) q = qe;
        }
        double qlo = tp_qp2qscale(1), qhi = tp_qp2qscale(51);
        if (q < qlo) q = qlo;
        if (q > qhi) q = qhi;
        return q;
    }

    double fps = e->tp_fps > 0 ? e->tp_fps : 25.0;
    double ovf_window = 2.0 * (e->tp_target * fps / n);      /* 2 s of bits */
    double final_bits = e->tp_ebits[e->tp_n];
    if (final_bits > 0) {
        double video_pos = e->tp_ebits[idx] / final_bits;
        double sf = sqrt((1.0 - video_pos) * n);
        ovf_window *= 0.5 * (sf > 0.5 ? sf : 0.5);
    }
    if (ovf_window > 0) {
        double diff = (spent + pend) - e->tp_ebits[idx];
        double f = (ovf_window - diff) / ovf_window;
        if (f < 0.5) f = 0.5;
        if (f > 2.0) f = 2.0;
        q /= f;
    }
    /* A gate at one second into the STREAM does not work here. Under the GOP
 * splitter each worker is its own encoder with its own cursor, so that
 * gate would re-arm every GOP and switch the term off for the first
 * second of each -- 60% of a short tail GOP. Count ACCOUNTED frames
 * instead, which is the sample size the ratio actually needs. */
    {
        double w = (double)idx / n * 100.0;
        if (w > 1.0) w = 1.0;
        if (w > 0 && k != 1.0) q *= pow(k, w);
    }
    double qmin = tp_qp2qscale(1), qmax = tp_qp2qscale(51);
    if (q < qmin) q = qmin;
    if (q > qmax) q = qmax;
    return q;
}

/* CRF content adaptation, Y264_CRF_CPLX, DEFAULT ON. MEASUREMENT TRAP: a
 * matched-CRF-NUMBER sweep (`bdcompare --points`) reads this gate as a large
 * LOSS (samsung +9.30%, touchdown +10.71%) because translating the CRF axis is
 * most of what it does; that is ladder placement, not quality. Gated with
 * `scripts/bd_at_rate.py` at matched achieved BITRATE, 12 clips, four targets
 * each: median -5.17%, 11 of 12 negative, worst +1.24% at the anchor below.
 * ducks -20.69, park_joy -11.86, tempete -8.32, bus -7.83. It is the largest
 * quality arm here by about a factor of three.
 *
 * Why it is that big: the tell is the intra frame's share of the bits. On
 * the clips we lose, the reference encoder's streams spend about half as
 * much on the intra frame as ours did, and our split did not move with
 * content. This gate is exactly the DC that moves it.
 *
 * Y264_CRF_CPLX=0 disables it.
 *
 * With mb-tree on, the base QP is crf plus the fitted level and frame-rate
 * terms (rc_set_qp_crf), and the frame-level content adaptation is the DC of
 * the per-MB AQ field. That DC exists only when the AQ offset is anchored to
 * an ABSOLUTE constant, strength*(l - anchor), rather than to the frame mean:
 * centring on the frame mean removes exactly that DC. crf_frame_dc carries
 * the rest of it, at its own strength, onto the anchor's base QP.
 * Resolved in warm_lr_statics: read by the lookahead/mb-tree worker threads. */
int crf_cplx_env(void)
{
    static int v = -1;
    if (v < 0) { const char *s = y264_env("Y264_CRF_CPLX"); v = s ? (atoi(s) ? 1 : 0) : 1; }
    return v;
}

/* ABR qcompress for the pipelined decide. Warmed static: async-chain decides
 * run on the stair driver thread. */
double abr_qcomp_env(void)
{
    static double v = -1.0;
    if (v < 0) { const char *s = y264_env("Y264_ABR_QCOMP"); v = s ? atof(s) : 0.6; }
    return v;
}

/* type: 0 = I, 1 = P, 2 = B. is_ref: whether this frame is a reference (drives
 * nal_ref_idc / dec_ref_pic_marking). src[] are the source planes to encode. */
/* Per-frame QP from the base (P) QP. I frames drop a few QP (they are referenced
 * most; ip_ratio ~1.4 -> ~3 QP), B frames rise (pb_ratio; referenced B less). */
/* A6 (Y264_ABR_VBVOV, default 0.25; 0 disables): with a VBV the rate-factor
 * integrator's tolerance window is capped at this fraction of the buffer.
 * The plain-ABR window is 2 x tolerance x bitrate x sqrt(seconds elapsed),
 * seconds of bits, so a sustained overspend of most of a one-second buffer
 * reads as a +18% nudge and the buffer drains into the next IDR (ducks CBR:
 * +17.9% and seven underflows). Tying the window to the buffer makes the
 * same drift saturate the overflow term at 2x, which is the response CBR
 * needs. 0.25 beat 0.5 on every 720p cell (ducks CBR +2.2% vs +4.2%, park_joy
 * +1.4% vs +2.7%) and 1.0 lost on all of them; below 0.25 was not swept.
 * Without a VBV the window is unchanged, so plain ABR is untouched. */
double abr_vbvov_frac(void)
{
    static double v = -1.0;
    if (v < 0) { const char *s = y264_env("Y264_ABR_VBVOV"); v = s ? atof(s) : 0.25; if (v < 0) v = 0; }
    return v;
}

/* Under the rate-factor ABR controller, scale the B QP
 * cascade by the TARGET rate. On the 29-clip table the controller lost to
 * the previous model only at the top of the rate range (riverbed 12.5 and
 * crowd_run 24 Mbit/s), and the cascade at 0 recovered ducks (-7.4) while
 * costing sintel (+6.7): the two ends want opposite cascades, keyed by bits
 * per pixel per frame. Scale 1 at or below 0.10 bpp,
 * 0 at or above 0.40, linear between. A rate-keyed rule, not a
 * content-feature selector (that class is closed).
 * DEFAULT ON (2026-09-03). ABR ladders vs the unscaled controller, t1,
 * 120f: ducks -7.50%, riverbed -1.52, crowd_run -1.17, park_joy -0.24;
 * samsung, sintel, foreman, stockholm +0.00 (scale 1 there, byte-identical).
 * Always on. */
double abr_pbrate_scale(const yah264_encoder_t *e)
{
    const double lo = 0.10, hi = 0.40;   /* bits per pixel per frame */
    if (!e->abr_rf2 || !e->mbtree_rate || e->width <= 0 || e->height <= 0) return 1.0;
    double bpp = e->abr_target_bpf / ((double)e->width * e->height);
    if (bpp <= lo) return 1.0;
    if (bpp >= hi || hi <= lo) return 0.0;
    return (hi - bpp) / (hi - lo);
}

/* The bytes of a versioned rc_state the caller declared, or 0 when its size
 * is outside [YAH264_RC_STATE_MIN_SIZE, sizeof]. A field is present when it
 * ends inside that size. */
static size_t rc_state_size(int size)
{
    if (size < (int)YAH264_RC_STATE_MIN_SIZE || size > (int)sizeof(yah264_rc_state_t)) return 0;
    return (size_t)size;
}
#define RC_STATE_HAS(n, f) (offsetof(yah264_rc_state_t, f) + sizeof(((yah264_rc_state_t *)0)->f) <= (n))

/* Is this the frame that gets bounded against its own MEASURED size?
 *
 * Only the first coded frame of the encoder instance, and only where the
 * predictive clamp is the sole line of defence: VBV with no bitrate target and
 * no pass-1 record, i.e. capped VBR and CQP+VBV. ABR/CBR keep their integrator
 * and 2-pass has real bits for frame 0, so both are left exactly as they were
 * and stay bit-for-bit identical.
 *
 * WHY ONLY THE FIRST. Not because later frames never need it -- one of them
 * demonstrably does (the scene-cut residue). Because the first frame is the only one
 * that reaches this function at every thread count. Instrumented on samsung at
 * 18 threads, 28 of 180 frames arrive at emit_frame; the rest are coded by the
 * stair/fpipe pipelined routes, which stash their own NALs. Bounding here alone
 * would therefore make the output depend on how many threads coded it, and
 * thread-invariant output is not something to trade for a compliance cell. The
 * instance's first frame is always the serial anchor -- no burst can be in
 * flight before one exists -- so restricted this way the bound is reached
 * identically at 1 thread and at 18. */
static int vbv_first_bounded(const yah264_encoder_t *e)
{
    return e->vbv_on && e->vbv_first_bound && !e->abr_on && !e->tp_pass;
}

/* Capped ABR: the measured-size bound on every frame of a TIGHT burst.
 *
 * The burst gate already sends a burst down the serial schedule when its
 * predicted trajectory comes near the bottom of the buffer, after an IDR, while
 * warm and on a content jump; there the stair and fpipe are off and each frame
 * reaches emit_frame's serial body, so the retry window costs nothing but W2's
 * overlap on those frames. What it buys is the one thing the prediction cannot:
 * the post-cut P after a black run predicts at 1.1 Mbit from a scale trained on
 * skip-only frames and codes 7.7 Mbit against a 2 Mbit buffer (chimera 1080p,
 * 988 kbit/s, 1.5x cap). Coding it, reading the size and re-coding at a higher
 * QP is exact where every model is a guess.
 *
 * The gate is a pure function of decided state, so the same frames are bounded
 * at every thread count. */
static int vbv_abr_bounded(const yah264_encoder_t *e)
{
    /* A VBV always rides the pipeline now, so the !rcp_on term (the old
 * serial-VBV case) never fires; it costs nothing and keeps the predicate
 * honest if the pipeline is ever made optional again. */
    /* ...and every frame of an instance with no worker pool. Without one there
 * is no stair and no W2 (both need the pool), so every frame already takes
 * the serial emit and the retry window costs nothing but the re-codes that
 * fire. Non-tight bursts there used to escape the bound for consistency
 * with the threaded path, which threaded output no longer needs (owner,
 * 2026-09-25), and an unpromoted cut in one of them is exactly what the
 * prediction cannot see: samsung 720p, CRF with a 480 kbit cap, one
 * thread, a 307 kbit anchor into a 277 kbit buffer once weighted P stopped
 * weighting the brightness drift before the cut. */
    /* and a two-pass pass 2: its plan prices frames from pass 1's bits, which
 * cannot price a frame for the buffer (a GOP's first frame has no measured
 * scale at all). pass 1 only records, so it stays unbounded. */
    return e->vbv_on && e->tp_pass != 1
           && (!e->rcp_on || !e->pool || vbv_serial_now(e));
}

/* a frame on the serial schedule: in a tight burst, and every frame of a VBV
 * pass 2, which keeps its frame threads for the row wavefront but codes one
 * frame at a time so the measured-size bound reaches each. its decides still
 * pop pending frames at the next anchor, as on one thread: popping at fill
 * moved B frames off the plan (stefan+mobile+akiyo -0.97 dB at t3) */
int vbv_serial_now(const yah264_encoder_t *e)
{
    return e->vbv_on && (e->rcp_vbv_tight || e->tp_pass >= 2);
}

/* Either bound wants the serial emit: W2 does not know a frame's size until
 * w2_drain, by which point the NAL is appended and the RC has consumed it. */
int vbv_bounded_now(const yah264_encoder_t *e)
{
    return vbv_first_bounded(e) || vbv_abr_bounded(e);
}



/* a VBV pass 2, whose GOP instances carry the buffer and nothing else */
static int tp_vbv_join(const yah264_encoder_t *e)
{
    return e->tp_pass >= 2 && e->vbv_on;
}

/* the exporter coded the segment right before this one: its final occupancy
 * is this segment's first, exactly, so it replaces the handoff assumption.
 * with frames of other instances in between it is not, and the assumption
 * stands */
static void vbv_import_fill(yah264_encoder_t *e, const yah264_rc_state_t *c, size_t csz,
                            int frames_ahead)
{
    if (e->vbv_on && RC_STATE_HAS(csz, vbv_have) && c->vbv_have && frames_ahead <= 0) {
        double f = c->vbv_fill;
        if (f > e->vbv.size) f = e->vbv.size;
        if (f < 0) f = 0;
        e->vbv.fill = f;
        e->vbv_joined = 0;
    }
}

YAH264_EXPORT int yah264_encoder_rc_import(yah264_encoder_t *e, const yah264_rc_state_t *c, int frames_ahead)
{
    if (e && e->hw) return -1;
    if (!e || !c || !c->valid) return -1;
    size_t csz = rc_state_size(c->size);
    if (!csz) return -1;
    if (vbv_seg_on(e)) {
        if (c->target_bpf > 0.0 || e->rcp_n > 0 || e->frame_count > 0 || frames_ahead > 0) return -1;
        vbv_import_fill(e, c, csz, 0);
        e->vseg.num = c->st_cplx_total; e->vseg.den = c->st_cplx_weight;
        e->vseg.run_num = c->cum_actual; e->vseg.run_den = c->cum_target;
        e->vseg.bound = c->last_anchor_type;
        return 0;
    }
    if (!e->abr_on && tp_vbv_join(e)) {
        /* a two-pass pass 2 plans its own budget: only the buffer carries */
        if (e->rcp_n > 0 || e->frame_count > 0) return -1;
        vbv_import_fill(e, c, csz, frames_ahead);
        /* and what it spent past its budget, as the ABR carry does: each GOP
         * hit its own budget to a few percent and the errors of a CBR split
         * added up (-3 to -4% at three threads, +4% at one) */
        if (c->cum_target > 0.0) {
            double err = c->cum_actual - c->cum_target;
            e->tp_target -= err;
            e->tp_rem_target -= err;
        }
        return 0;
    }
    if (!e->abr_on || c->target_bpf <= 0.0) return -1;   /* not a pass-2 buffer-only export */
    if (e->abr_cum_actual > 0 || e->rcp_n > 0 || e->frame_count > 0) return -1;   /* only before the first frame */
    /* Continue a previous instance's controller instead of the seeds (see
 * yah264.h). Frames of instances in flight between the export and this
 * GOP are credited at the target rate on every ledger (the same in-flight
 * prediction a frame-threaded encoder makes, at GOP granularity). */
    double n = frames_ahead > 0 ? frames_ahead : 0;
    e->abr_cum_target = c->cum_target + n * e->abr_target_bpf;
    e->abr_cum_actual = c->cum_actual + n * e->abr_target_bpf;
    e->abr_qp = c->qp;
    for (int t = 0; t < 3; t++) {
        e->bm_abr.k[t] = c->scale[t]; e->bm_abr.have[t] = c->inited[t];
        e->bm_abr.meas[t] = c->cal[t]; e->bm_abr.qp[t] = c->calqp[t];
        e->slew_ref[t] = c->type_last_qscale[t];
        e->slew_set[t] = e->slew_ref[t] >= 0;
    }
    /* The public field names predate the internal ones; the mapping is
 * rf_work_sum = rfm_work, rf_owed_bits = rfm_owed, ptrack = itrk,
 * type_last_qscale = slew_ref (a QP), st_cplx = blur. */
    double n_done = c->target_bpf > 0 ? c->rf_owed_bits / c->target_bpf : 0.0;
    e->rfm_work = c->rf_work_sum + (n_done > 0 ? n * (c->rf_work_sum / n_done) : 0.0);
    e->rfm_owed = c->rf_owed_bits + n * e->abr_target_bpf;
    e->itrk_qp = c->ptrack_qp; e->itrk_wt = c->ptrack_norm;
    e->last_ref_qp[0] = c->last_ref_qp[0]; e->last_ref_qp[1] = c->last_ref_qp[1];
    e->last_ref_n = (e->last_ref_qp[0] >= 0) + (e->last_ref_qp[1] >= 0);
    e->blur_csum = c->st_cplx_total; e->blur_cwt = c->st_cplx_weight;
    e->last_anchor_type = c->last_anchor_type;
    if (RC_STATE_HAS(csz, rf2_kc_cal))
        for (int t = 0; t < 3; t++) { e->bm_rf2kc.k[t] = c->rf2_kc[t]; e->bm_rf2kc.have[t] = c->rf2_kc_cal[t]; }
    /* the recent window continues too, or a continued encode would read
     * its own first second against the whole ledger; frames in flight
     * decay it and come in at its own rate. it counts pictures, two a frame
     * under field coding; the ledger above credits one a frame */
    if (RC_STATE_HAS(csz, rf_rec_owed) && c->rf_rec_owed > 0.0 && c->rf_rec_work > 0.0) {
        double d = exp(-1.0 / rfm_pic_rate(e));
        double dn = pow(d, n * (e->pvmul > 1 ? e->pvmul : 1));
        double owed = c->rf_rec_owed * dn + e->abr_target_bpf * (1.0 - dn) / (1.0 - d);
        e->rfm_rec_work = c->rf_rec_work * (owed / c->rf_rec_owed);
        e->rfm_rec_owed = owed;
    }
    if (RC_STATE_HAS(csz, rf_rec_state)) {
        e->rfm_rec_lost = c->rf_rec_lost;
        e->rfm_rec_qcut = c->rf_rec_qcut;
        e->rfm_rec_state = c->rf_rec_state;
    }
    e->rf2_opened = 1;                  /* the opening belongs to the first instance only */
    vbv_import_fill(e, c, csz, frames_ahead);
    return 0;
}


YAH264_EXPORT yah264_rc_shared_t *yah264_rc_shared_new(void)
{
    struct yah264_rc_shared *s = calloc(1, sizeof *s);
    if (s) pthread_mutex_init(&s->mx, NULL);
    return s;
}


YAH264_EXPORT void yah264_rc_shared_free(yah264_rc_shared_t *s)
{
    if (!s) return;
    pthread_mutex_destroy(&s->mx);
    free(s);
}


YAH264_EXPORT int yah264_encoder_rc_share(yah264_encoder_t *e, yah264_rc_shared_t *s)
{
    if (!e || e->hw || !s || !e->abr_on || !e->abr_rf2 || e->tp_pass) return -1;
    if (e->frame_count > 0 || e->rcp_n > 0) return -1;
    e->rc_shared = s;
    pthread_mutex_lock(&s->mx);
    s->nlive++;
    pthread_mutex_unlock(&s->mx);
    return 0;
}


YAH264_EXPORT int yah264_encoder_vbv_handoff(yah264_encoder_t *e, int nframes)
{
    if (!e || e->hw || !e->vbv_on || nframes <= 0) return -1;
    if (e->frame_count > 0 || e->vbv_ndec > 0) return -1;
    e->vbv_lag = 0;     /* only coded frames can prove the level it leaves */
    /* a pass 2 decides per picture, two a frame under field coding */
    e->vbv_exit_n = (e->tp_pass >= 2 || vbv_seg_on(e)) && e->fields ? 2 * nframes : nframes;
    /* Half of the refill a frame leaves at the average rate (the target
 * under a bitrate, the cap otherwise), floored so a CBR-like pair, which
 * leaves none on average, still gets a corridor rather than a wall. */
    double keep = e->abr_on && e->param.rc.vbv_maxrate > 0
                ? 1.0 - (double)e->param.rc.bitrate / e->param.rc.vbv_maxrate : 0.5;
    double k = 0.5 * keep;
    if (k < 0.1) k = 0.1;
    /* a pass 2's level is where its plan ends the GOP, so only its last
     * frames answer to it: climbing at a quarter of the refill from a key
     * that drained the buffer held a whole 30-frame GOP at 350/350/350 under
     * the corridor, 7% under target */
    if (e->tp_pass >= 2)
        k = 1.0;
    /* capped CRF's plan brings the buffer back and the corridor only guards
     * it: a key needs far more than a quarter of the refill after it */
    if (vbv_seg_on(e))
        k = 0.75;
    e->vbv_exit_k = k;
    return 0;
}


YAH264_EXPORT int yah264_encoder_rc_state(const yah264_encoder_t *e, yah264_rc_state_t *dst)
{
    size_t dsz = dst ? rc_state_size(dst->size) : 0;
    if (!dsz) return -1;
    yah264_rc_state_t full, *out = &full;
    memset(out, 0, sizeof *out);
    out->size = dst->size;
    if (e && !e->hw && !e->abr_on && tp_vbv_join(e)) {
        out->valid = 1;
        out->cum_target = e->tp_target;
        out->cum_actual = e->tp_actual + e->tp_framing;
        out->vbv_fill = e->vbv.fill;
        out->vbv_have = 1;
        memcpy(dst, out, dsz);
        return 0;
    }
    if (e && !e->hw && vbv_seg_on(e)) {
        out->valid = 1;
        out->st_cplx_total = e->vseg.num; out->st_cplx_weight = e->vseg.den;
        out->cum_actual = e->vseg.run_num; out->cum_target = e->vseg.run_den;
        out->last_anchor_type = e->vseg.bound;
        out->vbv_fill = e->vbv.fill;
        out->vbv_have = 1;
        memcpy(dst, out, dsz);
        return 0;
    }
    if (!e || e->hw || !e->abr_on) { memcpy(dst, out, dsz); return -1; }
    out->valid = 1;
    out->target_bpf = e->abr_target_bpf;
    out->cum_target = e->abr_cum_target; out->cum_actual = e->abr_cum_actual;
    out->qp = e->abr_qp;
    for (int t = 0; t < 3; t++) {
        out->scale[t] = e->bm_abr.k[t]; out->inited[t] = e->bm_abr.have[t];
        out->cal[t] = e->bm_abr.meas[t]; out->calqp[t] = e->bm_abr.qp[t];
        out->type_last_qscale[t] = e->slew_ref[t];
    }
    out->rf_work_sum = e->rfm_work; out->rf_owed_bits = e->rfm_owed;   /* names: see rc_import */
    out->ptrack_qp = e->itrk_qp; out->ptrack_norm = e->itrk_wt;
    out->last_ref_qp[0] = e->last_ref_qp[0]; out->last_ref_qp[1] = e->last_ref_qp[1];
    out->st_cplx_total = e->blur_csum; out->st_cplx_weight = e->blur_cwt;
    out->last_anchor_type = e->last_anchor_type;
    for (int t = 0; t < 3; t++) { out->rf2_kc[t] = e->bm_rf2kc.k[t]; out->rf2_kc_cal[t] = e->bm_rf2kc.have[t]; }
    out->rf_rec_work = e->rfm_rec_work; out->rf_rec_owed = e->rfm_rec_owed;
    out->rf_rec_lost = e->rfm_rec_lost; out->rf_rec_qcut = e->rfm_rec_qcut;
    out->rf_rec_state = e->rfm_rec_state;
    if (e->vbv_on) { out->vbv_fill = e->vbv.fill; out->vbv_have = 1; }
    memcpy(dst, out, dsz);
    return 0;
}

/* a live rate event: retarget in place (docs/live-control.md). Owed and spent
 * scale by r, so the ledger QP moves to the new target; the slew and tracking
 * references move with it, and the carried balance is capped at one second. */
void rc_ctl_retarget(yah264_encoder_t *e, int kbps, int maxrate, int bufsize)
{
    double fps = (e->param.timebase.fps_num > 0 && e->param.timebase.fps_den > 0)
               ? (double)e->param.timebase.fps_num / e->param.timebase.fps_den : 25.0;
    double fdiv = e->fields ? 2.0 : 1.0;
    if (kbps <= 0) {
        /* a buffer-only change still ends a refit: it moves what the
         * groups measure against */
        e->rt_fit = 0;
        e->rt_fast = 0;
    }
    if (kbps > 0 && e->abr_on && e->abr_target_bpf > 0) {
        double nb = (double)kbps * 1000.0 / fps / fdiv;
        double r = nb / e->abr_target_bpf;
        double dq = -6.0 * log2(r);
        e->rfm_owed *= r;
        e->abr_cum_target *= r;
        e->abr_cum_actual *= r;
        e->rt_shadow *= r;
        /* frames decided before this decision, coded or not, were decided at
         * the old rate: they join the sums at r times their bits, like every
         * frame before them (rules (a) and (c)). charged whole against the new
         * target, the frames in flight at a 10x step down came to a second of
         * debt, repaid by several QP of feedback through the first second */
        for (int i = 0; i < e->rcp_n; i++) {
            struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
            /* bits already in a slot not yet committed were coded before
             * this decision, whoever's they are: they join the sums at r times
             * their size, as the committed ones just did. a frame still to
             * come carries r to its fill */
            if (p->filled && !p->dropped)
                e->abr_cum_actual += (r - 1.0) * p->bits;
            p->rs *= r;
        }
        for (int i = 0; i < e->rt_own_n; i++)
            e->rt_own[i].rs *= r;
        double prior = 0.0;
        e->rfm_drop *= r;
        /* with a buffer, a step up is left to the buffer, whose fill already
         * paces it: refit there, bbb's CBR 10x step up ran its first second
         * 60% over */
        if ((r < 1.0 / 3.0 || r > 3.0) && e->abr_rf2 && !e->rc_shared && (!e->vbv_on || r < 1.0)) {
            e->rt_fit = 1;
            e->rt_fast = 0;     /* a new large step restarts, short memory included */
            e->rt_fit_k = RT_FIT_K0;
            prior = dq / RT_FIT_K0 - dq;
        } else {
            /* any other step ends a refit and its short memory: they were
             * measuring the move this step has replaced */
            e->rt_fit = 0;
            e->rt_fast = 0;
        }
        if (e->rt_fit)
            rc_fit_mark(e, atomic_load_explicit(&e->rcp_seq, memory_order_relaxed) + 1);
        for (int t = 0; t < 3; t++)
            if (e->slew_set[t]) e->slew_ref[t] += dq;
        e->itrk_qp += dq * e->itrk_wt;
        for (int k = 0; k < e->last_ref_n; k++)
            e->last_ref_qp[k] += dq;
        e->rt_done = 1;
        e->abr_qp += dq;
        if (e->abr_qp < 1) e->abr_qp = 1;
        if (e->abr_qp > 51) e->abr_qp = 51;
        /* a B landing before the next anchor codes on this base */
        int q = e->qp + (int)lround(dq);
        e->qp = qp_bound(e, q < 0 ? 0 : q > 51 ? 51 : q);
        e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
        /* the carried balance is at most one second of the new target, frames
         * already decided counted at their size, scaled as above */
        double inflight = 0.0;
        for (int i = 0; i < e->rcp_n; i++) {
            const struct rcp_pend *p = &e->rcp[(e->rcp_head + i) % RCP_MAX];
            /* the bits filled into the entries still pending, and the frames
             * not coded yet at their scaled prediction */
            inflight += (p->filled ? p->bits : 0.0) + (p->own_filled ? 0.0 : p->rs * p->pred)
                      - (p->dropped ? 0.0 : nb);   /* a dropped slot accrues no target */
        }
        for (int i = 0; i < e->rt_own_n; i++)
            inflight += e->rt_own[i].rs * e->rt_own[i].pred;
        double cap = (double)kbps * 1000.0, bal = e->abr_cum_target - e->abr_cum_actual - inflight;
        if (bal > cap) { e->abr_cum_actual += bal - cap; e->rt_shadow += bal - cap; }
        if (bal < -cap) { e->abr_cum_actual += bal + cap; e->rt_shadow += bal + cap; }
        e->abr_target_bpf = nb;
        e->rt_owed_end = e->rfm_owed + e->rfm_drop + e->rck.rfm_fb_t * nb * fps;
        e->param.rc.bitrate = kbps;
        if (prior != 0.0) {
            /* the landing's prior moves the base with the landing, as the
             * step itself does (a B coded after it takes the new rate); a
             * refit doesn't, below */
            rc_fit_shift(e, prior);
            int q2 = e->qp + (int)lround(prior);
            e->qp = qp_bound(e, q2 < 0 ? 0 : q2 > 51 ? 51 : q2);
            e->chroma_qp = y264_chroma_qp(e->qp, e->param.chroma_qp_index_offset);
        }
    }
    if (maxrate > 0 && e->vbv_on) {
        e->vbv.rate = (double)maxrate * 1000.0 / fps / fdiv;
        e->param.rc.vbv_maxrate = maxrate;
    }
    if (bufsize > 0 && e->vbv_on && e->vbv.size > 0) {
        double ns = (double)bufsize * 1000.0, old = e->vbv.size;
        e->vbv.fill *= ns / e->vbv.size;
        e->vbv.size = ns;
        e->vbv_seg_h *= ns / old;
        e->param.rc.vbv_bufsize = bufsize;
    }
}
