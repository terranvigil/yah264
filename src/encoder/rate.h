// Copyright (c) 2026, the yah264 authors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The interface between encoder.c and rate.c (internal).

#ifndef Y264_RATECONTROL_H
#define Y264_RATECONTROL_H

#include "encoder.h"
#include <pthread.h>

/* The shared rate ledger (yah264_encoder_rc_share): the four running sums the
 * RF2 decide reads, summed over every attached instance. */
struct yah264_rc_shared {
    pthread_mutex_t mx;
    double cplx_sum, wanted, actual, target;
    int nlive;              /* instances attached and not yet closed */
};

/* --- Deterministic fixed-lag RC feedback -----------------------------------
 * ABR/2-pass decisions read the committed ledger
 * plus PREDICTIONS for the in-flight frames; actuals commit on a schedule
 * keyed purely to DECIDE order -- a burst pops right after the next anchor's
 * decision -- so the RC-visible op sequence, and therefore the bitstream, is
 * identical at every thread count and pipeline engagement level (unlike
 * the reference encoder's threaded ABR). Fills stage actual bits in coding order on the API
 * thread and never touch the ledger; decides run serially in coding order
 * (API thread, or the stair driver between the serial_done / chain-submit
 * handshakes, which order every rcp access). */
#define RCP_MAX ((int)(sizeof ((yah264_encoder_t *)0)->rcp \
                     / sizeof ((yah264_encoder_t *)0)->rcp[0]))
#define RCP_WARM 12

/* encoder.c -> rate.c and back: every function the other file calls. */
double abr_qcomp_env(void);
double abr_vbvov_frac(void);
int frame_qp(const yah264_encoder_t *e, int type, int is_ref);
void la_th_wait_window(yah264_encoder_t *e);
int qp_bound(const yah264_encoder_t *e, int q);
double tp_bits_at(const yah264_encoder_t *e, int i, double q);
double tp_plan_qscale(yah264_encoder_t *e, int idx, double spent, double pend, const double pend_lo[3]);
double tp_qscale2qp(double q);
double anchor_leg_cost(const yah264_encoder_t *e);
double crf_max_clip(const yah264_encoder_t *e, double base, double raised, int off);
double frame_complexity_ilr(const yah264_encoder_t *e);
double frame_complexity_me(const yah264_encoder_t *e);
void rc_head_crf(yah264_encoder_t *e, int type, pixel *const src[3], int want_c);
void rc_head_serial(yah264_encoder_t *e, int type, int is_ref, pixel *const src[3]);
void rc_knobs_resolve(yah264_encoder_t *e);
void rcp_decide(yah264_encoder_t *e, int type, int is_ref, pixel *const src[3]);
void rcp_drop(yah264_encoder_t *e, int disp);   /* disp: the dropped frame's input number */
void rcp_fill(yah264_encoder_t *e, double bits, int disp);   /* disp: the coded frame's input number */
void rcp_flush_all(yah264_encoder_t *e);
void rcp_head(yah264_encoder_t *e, int type, int is_ref, pixel *const src[3]);
void rcp_reqp(yah264_encoder_t *e, int type, int is_ref);
void rcp_vbv_gate(yah264_encoder_t *e, int is_idr);
int rcp_vbv_lag_gate(yah264_encoder_t *e);
void rcp_note_first_build(yah264_encoder_t *e, double bits);
double rcp_vbv_vfill(const yah264_encoder_t *e, int drop_tail);
double rcp_vbv_vfill_bound(const yah264_encoder_t *e, int drop_tail);
int rcp_warm(const yah264_encoder_t *e);
double rcstep_qscale(double q, double last, double lstep, int widen_hi, int widen_lo);
double vbv_bound_limit(const yah264_encoder_t *e, double fill);
int frame_zone_qp(const yah264_encoder_t *e);
int frame_qpmin_hold(const yah264_encoder_t *e, int type, int is_ref);
int frame_casc(const yah264_encoder_t *e, int type, int is_ref);
int vbv_seg_on(const yah264_encoder_t *e);
int vbv_seg_last(const yah264_encoder_t *e);
double vbv_anchor_limit(const yah264_encoder_t *e, double fill, int type);
int vbv_seg_holds(const yah264_encoder_t *e, double left);
/* a key this far over its share of the segment is coded again: a QP step and a
 * half, so a near miss doesn't cost a build */
#define VBV_KEY_SLACK 1.19
/* how far under the level capped CRF returns to a joined segment starts, as a
 * share of the buffer: the miss the segment before is forgiven */
#define VBV_SEG_MISS (1.0 / 32)
double vbv_key_share(yah264_encoder_t *e, double bits);
int vbv_serial_now(const yah264_encoder_t *e);
void tp_build_plan(yah264_encoder_t *e);
double abr_pbrate_scale(const yah264_encoder_t *e);
int crf_cplx_env(void);
int vbv_bounded_now(const yah264_encoder_t *e);

/* the two seconds after a live retarget, when the ledger may move a whole
 * step per anchor; measured in the ledger's age, so owed bits the short
 * memory after a large step dropped (rfm_drop) still count */
static inline int rc_rt_slew_open(const yah264_encoder_t *e, double wanted)
{
    return e->rt_owed_end > 0 && wanted + e->rfm_drop < e->rt_owed_end;
}

#endif
