/*
 * encoder.h - internal encoder state
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef YAH264_ENCODER_INT_H
#define YAH264_ENCODER_INT_H

#include <pthread.h>
#include "yah264.h"
#include "paramsets.h"
#include "mbcode.h"
#include "motion.h"
#include "../dsp/metrics.h"
#include "../common/threadpool.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

/* One lowres 8x8 block analysed against one reference leg. Distortion and rate
 * stay in SEPARATE fields (TPL-ready): consumers compose a scalar via lr_cost;
 * TPL (later) reads the fields apart. d_inter is pure SATD; r_inter is a bit
 * count (0 until motion is priced). See docs/rate-control.md. */
typedef struct y264_lr_blk {
    int32_t d_inter;
    int32_t r_inter;
    int16_t mvx, mvy;
} y264_lr_blk;

/* Ring array size for the lookahead window (struct yah264_encoder.la[] and
 * la_thread.q[]): la_depth's own clamp (64) plus headroom for Y264_LA_BUF's
 * extra input buffering (docs/rate-control.md). la_depth itself --
 * the WINDOW a given mb-tree/scene-cut walk is capped at -- never grows past
 * 64; only ring CAPACITY (la_cap = la_ring + la_buf) uses the extra room. */
#define Y264_LA_CAP_MAX 80

/* One frame's mb-tree Phase A result against one pair of bracketing anchors. */
struct mbt_memo {
    int valid, past_poc, fut_poc;
    long *pi, *pin;
    signed char *plu;
    int *pmv;
    double *psw;
};

/* Distinct anchor subpel sets one mb-tree Phase A can share (encoder.mbt_sub).
 * A --bframes 3 --rc-lookahead 40 window brackets its sources with about 11
 * anchors, so 12 covers the default shape whole; past the cap a source falls
 * back to building into its worker's own set. Each set is 15 lowres planes --
 * 3.5 MB at 720p. */
#define Y264_MBT_SUB_MAX 12
#define Y264_LRSET_MAX (Y264_MBT_SUB_MAX + 8)

/* Narrowest pool that runs more than one grid at a time. Below it the
 * staircase (stair_ready) and the concurrent B leaves (fpipe_ready) decline to
 * engage. yah264_frame_thread_cap floors on it for the same reason:
 * refusing a worker a lone grid cannot use is cheap, but refusing the eight
 * that turn the multi-frame machinery on is not (measured 559 -> 433 ms on
 * CIF t18).
 *
 * That 559/433 measurement moved THREE gates at once, so it prices them
 * jointly and attributes nothing to any one. The lookahead lead is separated
 * out (LA_POOL_MIN in encoder.c): a pool of 2 running its own lookahead thread measures
 * -3.8% to -5.4%, so "a dedicated thread is pure overhead" is false for the
 * lead. It may still be true for the other two; nobody has separated those.
 *
 * The floor is 2, priced down from 8 one step at a time, each step measured:
 * floor 6 at t6 is 21-30% faster than floor 8 (bus 0.177->0.124s, foreman
 * 0.155->0.108, samsung 0.563->0.442) and flips all three cells to BEAT
 * the reference encoder (0.83-0.98x) where floor 8 reads 1.40-1.61x;
 * floor 4 at t4 is 22-24% faster (bus 0.197->0.154s, foreman 0.172->0.131)
 * and BEATS the reference encoder (0.84-0.85x); t5 26-29% faster (1.02-1.04x);
 * floor 2 at t3 is 18% faster (foreman 0.194->0.160s, 0.90x vs the reference encoder), t2 9%
 * (0.222s, 1.04x).
 * Thread counts above each step stay byte-identical across it, every lowered
 * floor is deterministic under load, and size moves at most +-0.3% (the
 * engaged mechanisms are the band-priced ones). 2 is the terminal value --
 * la_pool_min's own floor is 2 for the same reason ("a lead with no pool at
 * all leads nothing"), and --threads 1 has no pool. */
#define Y264_MT_POOL_MIN 2

/* Burst slots in the staircase ring (struct stair_ctx.bur[], and the per-POC
 * caches an anchor's still-streaming recon forces on its consumers).
 * Everything genuinely per-anchor lives in struct stair_burst, so the ring
 * widens with this constant; the CHAIN that executes a burst (driver, leaves,
 * bemit, serial_done, the ref-B pipeline) is a singleton, and stair_run_burst
 * drains one chain before submitting the next. So K > 2 buys reuse DISTANCE,
 * not concurrency: a launched slot is recycled K launches later instead of 2.
 * Raising it alone cannot change bits; running several chains concurrently is
 * what makes the extra slots run. */
#define Y264_STAIR_K 3

/* The list-0 clamp reaches K-1 BURSTS back and no further, whatever --ref is:
 * a launch drains until the ring holds fewer than K bursts, so when an anchor
 * preps, at most K-1 of its predecessors are still live and everything older
 * has been retired by construction. --ref decides whether the older of those
 * K-1 is REACHABLE from a list 0; it does not change how many there are.
 *
 * Two clamp slots per burst: its anchor and its reference B, both of which
 * a deep enough list 0 reaches while they stream. */
_Static_assert(Y264_STAIR_HOPS == (Y264_STAIR_K - 1) + 1,
               "the clamp set is exactly as deep as the burst ring allows");

/* Ceiling on the picture-buffer pool (struct dpb_bag below). The arithmetic
 * bound is K launches x (one anchor + that burst's reference B's) recycles
 * outstanding at once; 16 covers K=3 at every b-pyramid shape this encoder
 * builds. The pool is sized from the shape at open, not from this. */
#define Y264_DPB_POOL_MAX 16

/* 2-pass complexity compression . Named because the pass-2
 * budget solve and yah264_2pass_stat_weight -- which a GOP-parallel caller
 * uses to size each GOP's share of that budget -- have to agree on it. */
#define Y264_TP_QCOMP 0.6
#define Y264_TP_P1_QP 26     /* pass 1's fixed QP, and a VBV pass 1's floor */

#define LR_MV_INVALID  INT16_MIN
/* Reference legs of a lookahead entry. Fixed roles for now; Q7 generalises to
 * [list][dist] behind the same accessor, so no consumer indexes leg[] literally
 * beyond these names. */
enum { LR_LEG_PREV = 0,     /* vs previous display frame (push time) */
       LR_LEG_NEXT = 1,     /* vs next frame / future anchor (R1; unused R0) */
       LR_LEG_ANCHOR = 2,   /* vs previous typed anchor (anchor entries) */
       LR_NLEGS = 3 };

/* Every slice header syntax element of one picture, resolved once. Only
 * first_mb_in_slice differs between the slices of a picture: the slice type,
 * the reference lists, the weight table, the QP and the filter offsets are all
 * properties of the picture, so the header is DECIDED once here and WRITTEN
 * once per slice. Values, not bits -- a header that had to be re-derived per
 * slice is a header two slices could disagree about. */
struct slice_hdr {
    int type;                   /* 0 I, 1 P, 2 B */
    int is_idr, is_ref;
    int slice_type_ue;          /* 7 / 5 / 6: "all slices of this picture" */
    int pps_id;
    int frame_num_bits, frame_num;
    int field_flag;             /* the sequence may carry fields: the header
                                 * carries a field_pic_flag at all */
    int field_pic;              /* PAFF: this picture IS one field */
    int bottom_field;           /* ...and which parity, 0 top / 1 bottom */
    int idr_pic_id;
    int poc_type, poc_bits, poc_lsb;
    int direct_spatial;
    int active_ref;
    int l0_reorder_diff;        /* 0 = no ref_pic_list_modification_l0 */
    /* The list-0 reordering written OUTRIGHT: one command per active
 * reference, each naming that reference by its PicNum, so the list this
 * encoder built IS the list the decoder builds, whatever 8.2.4.2.5's
 * default derivation would have produced on its own. Every command is a
 * modulo subtraction from the running predecessor, which can reach any
 * PicNum -- including one EQUAL to the predecessor, which is why this
 * spelling and not a partial reorder: a non-reference FIELD shares its
 * frame_num with the reference pair in front of it, and a `--weightp 2`
 * duplicate slot names the very picture the command before it named.
 * Two callers: every field picture, and a frame picture carrying a
 * weighted duplicate. n == 0 is the ordinary frame list, where
 * l0_reorder_diff is the one the pyramid uses instead. */
    int l0_mod_n;
    int l0_mod_absm1[16];
    int wp_on, wp_denom;
    int wp_luma[16], wp_w[16], wp_o[16];
    int cabac_init;             /* write cabac_init_idc (CABAC, non-I) */
    int qp_delta;
    int deblock, deblock_a, deblock_b;
};

/* The most slices one picture may be cut into. A slice owns at least one
 * macroblock row, so this only binds above 4096 lines; it exists so the
 * per-picture slice map is a fixed-size member of the pipelined emit structs
 * rather than another allocation on the emit path. */
#define Y264_SLICES_MAX 256

/* One picture's coded slices as byte LENGTHS inside that picture's RBSP
 * buffer, which holds them back to back in coding order; each becomes its own
 * NAL. n == 0 is the failure the open-coded `size == 0` used to mean (an
 * entropy coder ran out of buffer), and n == 1 with len[0] == the old `size`
 * is every picture this encoder coded before --slices. */
struct slice_map {
    int      n;
    uint32_t len[Y264_SLICES_MAX];
};

struct y264_rcr;

/* The VBV buffer: capacity, delivery per picture and occupancy, in bits. One
 * ledger, with every walk over it -- the committed account, the pipeline's
 * virtual fill, the burst gate, the burst plan -- stepping through the
 * rcbuf_* helpers in encoder.c. */
struct rc_buffer {
    double size;
    double rate;
    double fill;
};

/* The rate-control calibration constants, and the few tunables still read
 * from the environment. rc_knobs_resolve fills them once at open, so no
 * decide path calls getenv. */
struct rc_knobs {
    double abr_pbf;
    double rfm_slew;            /* the ledger QP's slew per anchor, x qp_step */
    double rfm_slew_fb, rfm_slew_fb_up, rfm_fb_t;  /* a cold opening's slew for its first rfm_fb_t seconds: falling, and rising after an intra-fit opening or on a shared ledger */
    double rfm_open_iw;         /* the opening I's weight in an unshared ledger after a lowres-fit opening */
    double rfm_degen;           /* complexity per MB under which a frame stays out of the ledger (0 = none) */
    double pf_slew;             /* per-frame rf model: its per-type slew, x qp_step */
    double ovc_gain, ovc_gain_up, ovc_gain_cbr, ovc_gain_cbr_up, ovc_lo, ovc_hi;   /* feedback: QP per window of error (under, over, CBR), and its bounds */
    double ovc_win, ovc_t0;     /* feedback window: x ratetol seconds of target, sqrt growth past t0 s */
    double itrk_decay;          /* the mid-stream I frame's P track decay (0 = no track) */
    double blur_decay;          /* per-frame model: the complexity blur's decay */
    double open_ia, open_ib, open_ic, open_imargin;
    double open_tex_t, open_tex_g, open_tex_m;  /* the opening I's offset on low-texture content, no lookahead */  /* the opening QP's intra fit, and RF2's margin under it on flat content */
    double open_ioff, open_ip0, open_rfs;  /* per-frame openings: fit offset, rf prior QP, rf ledger seed per sqrt(mbs) */
    double vbv_posti_raise, vbv_posti_n;  /* CRF+VBV: an intra raised this far sends the next n anchors serial */
    double vbv_cbr_dive;        /* CBR: rate factor this far under the bits model's QP regime -> serial burst */
    double vbv_seg_frac;        /* capped CRF: the level a segment hands its buffer on at */
    double vbv_fill_frac, vbv_fill_h, vbv_fill_hup, vbv_fill_min;  /* pass 2: fill target, horizon below / above it, floor */
    double abr_vbvov_grow, abr_vbvov_pow;
    double abr_vbvov_vbr;      /* capped VBR's overflow window, as a fraction of the buffer */
    double rf2_seed_a, rf2_seed_b, rf2_seed_c;
    double rf2_iseed_a, rf2_iseed_b, rf2_iseed_c;  /* the operating-point fit (rf2_open_iqp): the flat route and the opening's upper bound */
    double vbv_plan_h, vbv_plan_t;
    double vbv_plan_tj;        /* in a segment that assumed the handoff occupancy, the floor of the plan's target (vbv_burst_plan_qp) */
    int    vbv_plan;           /* Y264_VBV_PLAN: the capped-VBR burst plan on (vbv_plan_on) */
    int    vbv_posti;          /* Y264_VBV_POSTI (default 1): under capped VBR the anchor after an intra frame, or after one the buffer raised, takes the serial schedule */
    double vbv_low;            /* Y264_VBV_LOW (default 0.25): under capped VBR a burst that starts under this fraction of the buffer takes the serial schedule */
    double crf_base, crf_slope, crf_cap;
    double crf_level, crf_fps_slope;
};

/* One calibrated bits model, the shape every rate-control mode predicts with:
 * bits = k * complexity / qscale, k learned per frame type from coded frames
 * as bits * qscale / complexity (the rcbm_* helpers in encoder.c). The
 * complexity domain differs by user -- full-resolution SATD for the serial
 * ABR and VBV, the lowres arrival sums for the pipelined ones -- but the model
 * and its update are the same: an EMA of per-frame ratios, or (the pipelined
 * VBV model) the ratio of decayed sums num/den, which weighs each frame by its
 * complexity. qp and cplx hold the regime it was measured in (EMAs, read by
 * the extrapolation guards); have[] says k holds a value (measured or
 * seeded), meas[] that it has been measured. */
struct rc_bmodel {
    double k[3];
    double num[3], den[3];
    double qp[3], cplx[3];
    int    have[3];
    int    meas[3];
};

struct yah264_encoder {
    yah264_param_t param;
    struct y264_rcr *rcr;       /* rate-control record/replay (rcreplay.h), NULL = off */
    struct y264_hw *hw;         /* the hardware session when this handle is the hardware mode; every entry point dispatches on it first */
    struct hw_sc   *hw_sc;      /* its causal scene-cut state (hw_scenecut_probe) */

    int width;
    int height;
    /* --slices, resolved at open. nslices is the coded slice count (1 = one
 * slice per picture, the default and the only shape before this item):
 * slice s owns macroblock rows [slice_row0[s], slice_row0[s+1]), so
 * slice_row0 holds nslices+1 entries and ends at height_in_mbs, and
 * slice_y0[mby] is the first row of the slice containing row mby. Both
 * arrays stay NULL at nslices 1. A pure function of the parameters and the
 * frame size, so it is the same on every thread and every frame. */
    int nslices;
    int     *slice_row0;
    int16_t *slice_y0;
    int width_in_mbs;
    int height_in_mbs;
    int padded_w;           /* width_in_mbs * 16 */
    int padded_h;           /* height_in_mbs * 16 */

    /* Chroma subsampling. cf_idc is H.264 chroma_format_idc (1/2/3). sub_w/sub_h
 * are SubWidthC/SubHeightC: the luma:chroma sample ratio per axis (2 = half
 * resolution, 1 = full). 4:2:0 = (2,2), 4:2:2 = (2,1), 4:4:4 = (1,1). Chroma
 * plane dims are padded_w/sub_w x padded_h/sub_h. */
    int cf_idc;
    int sub_w, sub_h;

    y264_sps_t sps;
    y264_pps_t pps;

    /* Custom quantisation matrices. cqm_on selects between the flat default
 * (cqm unused, quant kernels take their byte-identical fast path) and the
 * JVT scaling lists held in `cqm`. */
    int        cqm_on;
    y264_cqm_t cqm;

    uint32_t cpu;
    y264_pixel_fn_t pixel;  /* dispatched kernels, wired for later phases */

    /* MB-aligned working planes (edge-replicated from the input picture). */
    pixel   *plane[3];
    int      pstride[3];

    /* Reconstructed planes (MB-aligned) and per-4x4 nnz grids for CAVLC context.
 * ref[] holds the previous reconstructed frame, the reference for P slices. */
    pixel   *rec[3];
    /* the most recently CODED frame's recon planes. rec[] is only a label for
 * "the buffer the next frame codes into" -- reference handoff rotates the
 * buffer away (dpb swap / ref1 swap), so the public recon API tracks the
 * coded frame's actual buffer here. */
    pixel   *rec_out[3];
    int      rec_raw;           /* rec_out stopped short of deblocking (recon_raw) */
    pixel   *ref[3];            /* list-0 reference (previous anchor recon) = refring[0] */
    pixel   *ref1[3];           /* list-1 reference (future anchor recon), for B */
    /* B-pyramid list-1: the DPB picture itself, not a copy. Pointing the slice at
 * the DPB plane lets the half-pel registry match its CACHED hpel (built once at
 * dpb_store); a copy into ref1[] would never match by pointer, so every B
 * would rebuild the list-1 half-pel planes from scratch. NULL = no pyramid list-1
 * (the flat-B path, where ref1[] holds the anchor recon and has no DPB entry). */
    pixel   *cur_l1p[3];
    /* Multi-reference ring for the IPPP path (list-0, most-recent-first). refring[0]
 * aliases ref[]. nref is the configured count; nref_valid grows as refs
 * accumulate after an IDR (min(nref, frames since IDR)). */
    int      nref;
    int      nref_b0;      /* a flat B's list-0 cap: its future anchor takes a DPB slot */
    int      nref_valid;
    pixel   *refring[16][3];
    int      refring_fn[16];
    int      refring_poc[16];
    /* A2: precomputed half-pel luma planes, rebuilt per slice for the references
 * ME searches (indices 0..nref-1 = list 0, index nref = list-1 anchor for B).
 * hpel_scratch holds the horizontal 6-tap intermediates during a build. */
    pixel        *hpel_buf[17][3];      /* [ref][H,V,C] */
    /* Non-pyramid per-buffer half-pel ownership: each rotating reference buffer
 * (rec / ref1 / refring) owns an H/V/C triple that travels with it as the
 * pointers rotate, so a stored anchor recon is 6-tap filtered exactly once
 * (the dpb_store hpel cache's flat-path analogue). Valid flags travel with
 * the buffers too; a triple is only consulted while its buffer sits in the
 * current reference set, where content and hpel are always consistent. */
    int           flat_hp_on;
    pixel        *rec_hp[3];
    int           rec_hpv;
    pixel        *ref1_hp[3];
    int           ref1_hpv;
    pixel        *ring_hp[16][3];
    int           ring_hpv[16];
    y264_hpel_ref_t hpel_ctx[17];
    int32_t      *hpel_scratch;
    int           hpel_ws_n;            /* per-worker hpel scratch slots (parallel build) */
    size_t        hpel_ws_bytes;        /* size of each; grows with the band height */
    int32_t      *hpel_scratch_ws[64];
    int           hpel_on;              /* built + registered this run */
    int8_t  *nnz[3];
    int      nnz_stride[3];
    int8_t  *i4mode;
    int      i4mode_stride;
    int     *mbcbp;             /* per-MB cbp cache for CABAC context */

    /* Per-4x4 motion fields carried across the frame for MV prediction (L0, L1). */
    int16_t *mvx, *mvy;
    int8_t  *refidx;
    int16_t *mvx1, *mvy1;
    int8_t  *refidx1;
    int16_t *mvdx, *mvdy, *mvdx1, *mvdy1;   /* per-4x4 abs mvd, CABAC context */
    int8_t  *aq_off;                        /* per-MB AQ QP offset (NULL = AQ off) */
    uint32_t *mbvar;                        /* per-MB luma {sum, sum of squares}
                                             * of the picture last prepped */
    const pixel *mbvar_src;                 /* ... whose source plane this is */
    uint8_t *mbqp;                          /* per-MB coded QP, for deblock */
    uint8_t *mb_tr8;                        /* per-MB: 8x8 transform used (for deblock) */
    float    aq_strength;                   /* variance-AQ strength */
    /* AQ anchor shape, resolved once at open (never read from the
 * environment on a worker thread). aq_abs 1 = offset against the absolute
 * anchor instead of the frame mean. See crf_cplx_env in rate.c. */
    int      aq_abs;
    double   aq_anchor;
    double   aq_dcstr;                      /* the AQ frame-level (DC) strength on the CRF base QP (Y264_AQ_DC) */
    int      aq_rabr;                       /* AQ takes its bitrate-target constants (1 = ABR, 3 = two-pass) */
    double   aq_dcfloor;                    /* crf_frame_dc's variance floor under one-pass ABR */
    double   aq_pull;                       /* aq_analyze's centre pull toward aq_bref */
    double   aq_bref;                       /* the level aq_analyze's centre is pulled to */
    double   crf_dc;                        /* this anchor's DC delta on the CRF base QP (crf_frame_dc) */
    /* Co-located motion of the list-1 anchor, saved for B direct modes. */
    int16_t *colmvx, *colmvy;
    int8_t  *colref;
    int16_t *colpoc;            /* per-4x4 referenced-picture POC (temporal) */
    int      colframepoc;       /* POC of the frame colmv came from (temporal seed) */
    int      col_l0poc0;        /* that frame's own list-0[0] POC (temporal legality) */
    int      mv_stride;
    /* The most recently coded frame's reference-list POCs (captured in
 * build_slice), used to resolve colpoc when it enters the DPB / col grid. */
    int      cur_l0poc[16];
    int      cur_l0n;
    int      cur_l1poc0;        /* B slices: list1[0] POC, else -1 */
    /* PAFF: the same three, kept PER PARITY. A field pair is stored once, after
 * its second field, and the grid it stores holds both fields' motion -- so
 * resolving a block's refIdx to a POC there has to use the list of the FIELD
 * that wrote the block, not whichever field happened to be prepped last.
 * Written at the end of each field's prep; read by dpb_store and by the
 * colocated commit, both of which walk a whole frame's grid. */
    int      fld_l0poc[2][16];
    int      fld_l0n[2];
    int      fld_l1poc0[2];
    /* Y264_DIRECT_AUTO: a per-slice direct-mode score, [0] temporal,
     * [1] spatial, counting macroblocks each mode would make skippable, with
     * a 9/10 decay once the total passes the macroblock count. Per encoder
     * instance, and the knob refuses threads > 1, because a running total
     * accumulated across frames is order-dependent and GOP workers do not
     * encode in slice order. */
    long     direct_score[2];
    long     dauto_pending[2];      /* serial path: counts of frames coded so far,
                                     * folded into direct_score at the next B prep */

    /* Decoded picture buffer for hierarchical B (b-pyramid). Each live reference
 * keeps its recon planes and list-0 motion (for co-located spatial-direct). */
    struct dpb_entry {
        pixel   *plane[3];
        pixel   *hpel[3];   /* cached half-pel planes (H,V,C), built once at store
 * time and reused by every frame that references this
 * picture -- avoids the per-encoded-frame rebuild */
        int      hpel_valid;
        int16_t *mvx, *mvy;
        int8_t  *refidx;
        int16_t *colpoc;    /* per-4x4: POC of the picture each block references
 * (resolved through the frame's own lists at store
 * time; -1 = intra/unused), for temporal direct.
 * Bit Y264_COLPOC_L1 marks a block that predicted
 * from list 1 only (its POC is the list-1 one). */
        int      col_l0poc0;/* this picture's own list-0[0] POC when it was
 * coded (-1 for an I picture): the slice-level
 * temporal-direct legality test */
        int      poc;
        int      frame_num;
        int      used;
    } dpb[16];
    int      dpb_size;          /* allocated DPB slots */

    /* The buffers a DPB slot lends its occupant, pooled so their lifetime is the
 * PICTURE's and not the SLOT's.
 *
 * A slot owns plane/hpel/mv for as long as the slot exists, so recycling it
 * hands the recon buffer to the next writer and rebuilds the half-pel and
 * colocated grids in place -- under the previous occupant, if a burst is
 * still searching it. That is what stair_slot_readers_wait blocks for, and
 * blocking is what converts the ring's width back into serialized waiting
 * (26-57 fires per encode, each joining an older chain outright).
 *
 * Pooled, a recycle takes a fresh bag and parks the retiring picture's bag
 * until nothing that could name it is still live. Nothing waits. The pool
 * only exists where Y264_STAIR_WIDE can engage (b-pyramid, nref <= 1, no
 * rcp), and an exhausted pool falls back to the wait, which is the shape
 * the code had before it. */
    struct dpb_bag {
        pixel   *plane[3];
        pixel   *hpel[3];
        int16_t *mvx, *mvy;
        int8_t  *refidx;
        int16_t *colpoc;
    } dpbp_free[Y264_DPB_POOL_MAX];
    int            dpbp_nfree;
    /* Parked: `seq` is the newest launch at the moment the bag was retired, so
 * every burst that can hold a pointer into it has seq <= this. Released
 * once the oldest live burst is newer than that -- one test that covers
 * readsets, the colocated redirect and the deferred recon replay alike,
 * instead of three that each have to stay complete. */
    struct { struct dpb_bag b; unsigned seq; } dpbp_pend[Y264_DPB_POOL_MAX];
    int            dpbp_npend;
    int            dpbp_n;      /* bags allocated; 0 = pool off, always wait */
    int      next_frame_num;    /* running FrameNum counter (reset at IDR) */
    int      last_ref_fn;       /* FrameNum of the most recently coded reference */
    int      b_pyramid;         /* 1 = referenced hierarchical B */
    int      cur_ref_l0_fn;     /* P slice: FrameNum to pin as list0[0] */
    int      prev_anchor_poc;   /* POC of the previous anchor (list-0 base) */
    /* The anchor before that one: hop 2 of the list-0 clamp set. Maintained
 * beside prev_anchor_poc on EVERY path that assigns it (the staircase
 * launch and the serial anchor), so like prev_anchor_poc it is coding-order
 * state and not a function of whether the concurrency engaged. -1 = none,
 * which is also what an IDR leaves behind (POC restarts there, so the
 * previous GOP's anchor is not a key any more). */
    int      prev_anchor_poc2;
    /* The same history for recent bursts' REFERENCE B's -- the other half
 * of the list-0 clamp set. A burst's reference B is coded right after its
 * anchor and so outranks every older picture on FrameNum, which puts it at
 * index 0 or 1 of every later P slice's list 0 at --ref >= 2: the nearest
 * streaming picture an anchor reads, not the furthest.
 *
 * Only [0] is read (the immediate predecessor's, which is the only burst
 * whose reference B an anchor row-gates against -- see stair_refbgate_elig).
 * A P anchor preps BEFORE its own launch pushes, so [0] names its
 * predecessor there. The array is K deep because that is what the push
 * costs anyway and a future round that reaches further wants the history to
 * already be there rather than to re-derive when it was safe to keep.
 *
 * Kept beside prev_anchor_poc on the same two paths and reset the same way
 * at an IDR, so it is coding-order state and never a function of what was
 * live. -1 = that burst had no single reference B (stair_refb_poc's shape
 * test, which is exactly the nrefb == 1 shapes). */
    int      refb_hist[Y264_STAIR_K];
    /* Y264_WEIGHTP_STAT: P slices prepped, P slices that carried any weight at
 * all, P slices that spent a duplicate slot on one (--weightp 2), and P
 * slices that carried ref 0 plain for letterbox bars (stat_wp_bar). The
 * census the mode's default rests on. */
    int      stat_wp_p, stat_wp_frame, stat_wp_dup, stat_wp_bar;
    /* Staircase depth: a streaming anchor's SOURCE-luma interior sum, the
 * wp-estimate substitute for its not-yet-readable recon. Computed at every
 * pyramid anchor arrival when the depth gate is on.
 *
 * A ring keyed by POC, not one scalar: at depth 2 the only clamped list-0
 * reference is the immediate predecessor, so "the last one" would be an
 * adequate key, but a K-slot burst ring can have K anchors streaming and a
 * consumer has to name the one it means. Written once per anchor in coding
 * order and searched NEWEST-FIRST, so with one chain in flight the lookup
 * returns exactly what a scalar would hold. Reset at IDR, since POC restarts there and
 * a stale same-POC entry from the previous GOP would otherwise be
 * reachable once lookups stop being "the newest".
 *
 * Reference B's are cached here too (same substitution, same POC key), so a
 * burst can contribute an anchor AND a reference B. */
    struct { int poc; uint64_t sum; int valid; } anchor_srcsum[2 * Y264_STAIR_K];
    int      anchor_srcsum_w;   /* next ring slot to write */
    int      cur_b_depth;       /* temporal depth of the B being coded (0 = anchor) */
    int      since_idr;         /* frames since the last key (managed; scenecut resets) */
    /* --open-gop. `open_gop` is the resolved flag; `poc_base` is the display
 * index of the last picture that really reset POC, i.e. the last IDR, so
 * poc = (frame_count - poc_base) * 2 stays monotone across every open key
 * and only an IDR puts it back to zero. Without open-gop poc_base is 0 and
 * since_idr is that same difference, which is why the default output does
 * not move. */
    int      open_gop;
    int      poc_base;
    /* POC of the most recent open key, or -1 when none is in force (an IDR
 * clears it). A picture AFTER that POC may not reference a picture before
 * it: the recovery_point promises a decode that starts at the key is exact
 * from the key onward, and a list reaching back over it makes that a lie.
 * The leading B frames are the deliberate exception -- their own POC is
 * below the key's, they are output before the recovery point, and the
 * promise excludes them. */
    int      rp_poc;
    /* And the one before it. A leading B is exempt from ITS key's bound, but it
 * is not exempt from the key before that one -- it is output after that
 * earlier recovery point, so a decode that started there has to reproduce
 * it. Visible only where a multi-reference list is longer than the gap
 * between two keys: at keyint 4 with --ref 3 the list reaches an anchor two
 * keys back, at keyint 20 it never does, which is why this needed the short
 * keyint the conformance cells run at to show up at all. */
    int      rp_poc_prev;
    int      cur_open_key;      /* the picture being emitted carries a
 * recovery_point SEI, whose recovery_frame_cnt is this
 * value minus one: 1 at an open-GOP key, the refresh
 * period at the start of an --intra-refresh sweep.
 * Set immediately around the one emit_frame call that
 * codes it, on the API thread, so the deferred emit
 * can copy it into its pending. */
    /* --intra-refresh. ir_period is the sweep length in frames (the caller's
 * keyint); ir_idr the display index of the last IDR; ir_j this picture's
 * position in its sweep, -1 on the IDR itself; ir_start_poc the POC of the
 * picture that opened the sweep. The list bound rides rp_bound: a picture
 * may reference nothing older than the frame just before its sweep began,
 * which is the last frame the previous sweep promised exact. */
    int      ir_on, ir_period, ir_idr, ir_j, ir_start_poc, ir_bound_poc;
    int      sc_have_prev;      /* lowres_prev holds a valid frame */
    /* Half-resolution luma for lookahead analysis (scene-cut ME etc.). lr_w/lr_h
 * are padded/2, so a 16x16 macroblock maps to one 8x8 lowres block. */
    int      lr_w, lr_h;
    pixel   *lowres_cur;        /* current frame, downscaled */
    pixel   *lowres_prev;       /* previous frame, downscaled */
    /* Source half-pel planes for the lowres copies
     * mb-tree reads as references (the two buffers lowres_cur/_prev swap
     * between, the coded anchor's copy, the buffered B's), so every phase
     * build mb-tree makes takes the same kind of plane the lookahead does */
    pixel   *lr_buf0;           /* the buffer lowres_cur started as */
    pixel   *lr_bufhp[2][3];    /* half-pel planes of buffer 0 / buffer 1 */
    pixel   *panchor_hp[3];     /* of code_panchor_lr */
    /* lowres plane -> its half-pel planes: cur, prev, panchor, the ring, la anchor, B */
    struct { const pixel *lr; pixel *const *hp; } hpreg[Y264_LA_CAP_MAX + 12];
    int      hpreg_n;
    pixel   *blowres_hp[8][3];  /* of blowres[i] */
    /* Per-macroblock lookahead costs/MVs from the last lowres analysis (cur vs
 * prev): intra and best-inter SATD, and the winning lowres MV. */
    int     *lr_intra, *lr_inter;
    int16_t *lr_mvx, *lr_mvy;
    /* mb-tree: per-MB QP offset for an anchor, from how much the buffered B's of
 * its mini-GOP depend on each of its macroblocks (backward propagation). */
    /* Early-skip probe settings, resolved once in encoder_open (never a lazy
 * static: workers read them concurrently). See y264_frame_t. */
    int      bskip_screen;                  /* exact zero-block screen, see y264_frame_t */
    int      b_preme_skip, b_preme_bits;    /* HD parity stage 2, candidates 1..3; */
    int      p_part_gate, rd_surv_rank;     /* see y264_frame_t for each one */
    int      dark_iadmit, dark_surv;        /* see y264_frame_t */
    int      dark_lift, dark_lift_p;        /* see y264_frame_t */
    int      lr_settle, lr_subgate;         /* HD parity stage 3, candidates 1 and 2 */
    int      mbt_depfloor;                  /* HD parity stage 3, candidate 3 */
    int      b_intra_band;                  /* band-level B intra-screen refusal (stage 4) */
    int      b8_band;                       /* band-level B_8x8 decline (stage 4) */
    /* Per-row-band summary of a buffered B's lookahead pair legs: three int32
 * per band (mean pair-leg cost, its CoV^2 x100, mean lowres intra cost),
 * computed at stash time because the legs live in the lookahead ring and the
 * macroblock loop cannot reach them. Sized 3*height_in_mbs, which covers
 * every band width down to one row. Carried like bseed: pending slot, per
 * buffered-B copy, and a burst-owned copy of the BYTES for the async stair. */
    int32_t *bseedb_pend;
    int32_t *bseedb[8];
    int      bseedb_bytes;
    int      mbtree_on;
    int      mbtree_apply;      /* mbtree_off is valid for the frame being emitted */
    int      mbtree_skip;       /* no propagation: compute/apply skipped */
    int      mbtree_rate;       /* CRF and ABR run the model fitted for mb-tree */
    int8_t  *mbtree_off;
    /* Per-MB lowres ANCHOR-leg MV (quarter-pel), stashed at pop for the P ME seed;
 * lr_seed_valid marks it populated for the frame about to be coded. */
    int16_t *lr_seed_mvx, *lr_seed_mvy;
    int32_t *lr_seed_cost;      /* per-MB lowres inter SATD (d_inter), the ME oracle cost */
    int      lr_seed_valid;
    pixel   *lowres_tmp;        /* scratch lowres for downscaling a buffered B */
    pixel   *code_panchor_lr;   /* previous anchor's lowres, retained at code time for
 * the behaviour-matched mb-tree buffered-B list0 cost */
    int      code_panchor_have; /* code_panchor_lr populated (0 right after an IDR) */
    int      code_panchor_poc;  /* its POC -- the buffered-B memo's past-leg key */
    long     code_panchor_push; /* its lookahead push index (gpq key; 0 = unknown) */
    /* Precomputed quarter-pel subpel planes for the two mb-tree lowres reference
 * legs (list0/list1). Index [phase] where phase = (fy<<2)|fx, 1..15 used
 * (phase 0 = integer = the ref plane itself). Each is lr_w*lr_h, stride lr_w.
 * Hoists blk8_satd_qp's per-candidate bilinear out of the lowres ME search. */
    pixel   *lr_subpel[2][16];
    int      lr_sub1_is_anchor; /* lr_subpel[1] holds the planes of la_anchor_lr (see lowres_anchor_me) */

    /* Per-worker mb-tree Phase-A workspace (parallel lowres ME over the lookahead
 * window; the float splat that accumulates onto the shared prop grids stays
 * serial for byte-identity). Allocated lazily to the pool thread count. */
    int      mbt_nws;                 /* number of per-worker slots allocated */
    pixel   *mbt_subpel[64][2][16];   /* private subpel legs per worker */
    /* Shared subpel phase-planes, keyed by the anchor lowres they were built
 * from. A source's legs are its bracketing ANCHORS', and a window holds far
 * fewer anchors than the pool holds workers -- ~11 at --bframes 3
 * --rc-lookahead 40 against 18 -- so the per-worker sets above hold the same
 * 15 planes rebuilt N times over. Built once per Phase A and read
 * concurrently; the per-worker sets stay as the fallback past the cap and
 * for a second Phase A that finds the cache claimed. */
    pixel       *mbt_sub[Y264_MBT_SUB_MAX][16];
    const pixel *mbt_sub_key[Y264_MBT_SUB_MAX];
    long         mbt_sub_stamp[Y264_MBT_SUB_MAX]; /* the anchor's push index behind the
                                       * key, -1 = empty: a ring slot is reused for a
                                       * new frame under the same pointer, so the
                                       * pointer alone cannot name a set across calls */
    unsigned     mbt_sub_use[Y264_MBT_SUB_MAX];   /* last call that read the set (LRU) */
    unsigned     mbt_sub_call;        /* Phase A call counter for the LRU */
    int          mbt_sub_n;           /* sets allocated (grows to the cap) */
    /* The phase-set pool both of the above draw on. A set is one buffer of
 * fifteen phase planes; the lookahead's two sets (lr_subpel) and the cache
 * slots (mbt_sub) point at pool sets instead of owning planes. A set the
 * lookahead built from a ring entry's lowres is published under (push index,
 * lowres pointer), and a cache miss that would build that very set from that
 * very pointer takes a reference to it instead. refs counts the holders:
 * the lookahead's two sets and the cache slots; a set at zero is free. All
 * fields under lrset_mx (the la thread and the walk both reach it). */
    struct y264_lrset {
        pixel       *pl[16];
        long         push;            /* published key, -1 = not published */
        const pixel *key;
        int          refs;
    } lrset[Y264_LRSET_MAX];
    int          lrset_n;             /* sets allocated */
    int          lrset_init;
    pthread_mutex_t lrset_mx;
    int          mbt_sub_obj[Y264_MBT_SUB_MAX]; /* pool set behind each slot, -1 = none */
    int          lr_sub_obj[2];       /* pool set behind each lr_subpel set, -1 = none */
    pixel   *mbt_lrtmp[64];           /* private downscale scratch per worker */
    double  *mbt_invq[64];            /* private invqscale scratch per worker */
    /* The AQ field of a source frame (mbtree_invqscale), cached by lookahead
 * push index: mb-tree asks for the same frame's field ~2.6 times over its
 * life (a window source, a buffered B, then the anchor). */
    struct invq_slot { long key; double *invq; float *aqoff; double *psw; int psw_ok;
                      pthread_mutex_t mx; } invq_cache[64];
    int invq_cache_init;
    y264_mbsums_t *mbsums;      /* by lookahead push index */
    int mbsums_n;
    float   *mbt_aqoff[64];

    /* Lookahead window: input is delayed la_depth frames so mb-tree can
 * propagate dependencies backward from future frames. Each entry is
 * analysed at push (lowres, scene-cut flag via a push-side replica of the
 * core's since_idr state machine, and for anchors a lowres ME against the
 * previous anchor); the core encodes entries as they pop. */
    struct la_entry {
        pixel   *plane[3];      /* padded input copy */
        pixel   *lowres;
        pixel   *lr_hp[3];     /* whole-run B placement: this frame's lowres half-pel
                                 * planes taken from the source (h, v, centre) */
        int      is_cut;        /* scene cut here (the core obeys this flag) */
        int      det_cut;       /* ...and it is the content's cut, not a forced key */
        int      is_idr;        /* a key, open or IDR */
        int      is_anchor;
        int      typed;         /* is_anchor finalized (lags one push: b-adapt
 * needs the next frame's backward cost) */
        int      poc;           /* display position since the last IDR, x2 */
        int      flat;          /* its flat luma macroblocks (PSY_FLAT_VAR), -1 = not counted */
        long     sum_icost;     /* frame-vs-prev intra sum, for the deferred
 * scene-cut decision (finalize, not push) */
        long     sum_cost[LR_NLEGS]; /* frame min(intra,leg) sums, per leg */
        int      sc_cleared;    /* flash suppression: a prior frame's finalize
 * cleared this frame's scene-cut candidacy */
        int32_t *d_intra;       /* per-MB lowres intra cost, own frame */
        pixel   *hint_lr;       /* yah264_encoder_lowres_hint, staged at push:
                                 * this frame's lowres plane and intra costs */
        int32_t *hint_di;
        int      hint;          /* staged for this push */
        y264_lr_blk *leg[LR_NLEGS]; /* per-MB per-leg {D,R,MV}: PREV = vs prev frame,
 * ANCHOR = vs prev anchor (anchor
 * entries) / vs prev anchor as the B's list-0
 * lowres pair (B entries, bleg_have); NEXT = the
 * B's list-1 lowres pair vs its future anchor. */
        int      bleg_have;     /* B entry: ANCHOR/NEXT pair legs filled */
        int      bleg_poc0, bleg_poc1;  /* the pair-leg anchor POCs */
        int      wp_vote;       /* percent of lowres SATD a frame-DC weight saves against the previous anchor, -1 unmeasured */
        int      aleg_have, aleg_poc0;  /* anchor entry: leg[LR_LEG_ANCHOR] is its field
                                         * vs the previous anchor (POC aleg_poc0), which
                                         * Phase A can reuse instead of re-searching */
        /* mb-tree Phase-A memoization: the per-source lowres-ME slice is a pure
 * function of (this frame, its bracketing past+future anchors), invariant
 * across every anchor's mb-tree that sources this frame while the window
 * slides. Cache it once, keyed on the two anchor POCs, and reuse -- kills
 * the O(window^2) re-ME. Byte-identical (pure memoization). Cleared when
 * the ring slot is reused at push. */
        long     push_idx;      /* absolute lookahead push index, 1-based (the
 * gpq key -- POC restarts per IDR and would
 * silently union GOPs) */
        struct mbt_memo memo;
    } la[Y264_LA_CAP_MAX];
    uint8_t *la_mem;            /* holds every la[] lowres, lr_hp, d_intra and leg array */
    int      la_depth;          /* window size in frames (0 = off); every
 * mb-tree/scene-cut window walk is capped at
 * this value regardless of la_cap */
    int      la_buf;            /* Y264_LA_BUF: extra input-buffering frames
 * ahead of the window (0 = no extra buffering) */
    int      la_ring;           /* the ring at a lead of 0: la_depth, or a
 * whole B run when the window is shorter */
    int      la_cap;            /* ring capacity = la_ring + la_buf; only
 * used for slot indices / wraparound / fill
 * threshold, never for a window walk bound */
    int      la_n, la_head;     /* buffered count, ring index of the oldest */
    long     la_push_seq;       /* pushes so far (assigns la_entry.push_idx) */
    int      la_since_idr;      /* finalize-side replica of since_idr */
    int      la_poc;            /* POC of the next frame to finalize, unless an IDR */
    pixel   *la_lr_prev;        /* lowres of the previously pushed frame */
    uint32_t *la_var;           /* var16x16's two sums per macroblock of the frame just pushed */
    /* the fade test's state, and its answer per push index for the dark-cut
 * gates; a slot holding another push reads as not fading */
    y264_fade_t la_fade_st, la_vfade_st;
    struct { long key; int on, slow; } la_fade[256];
    /* per push, the grain share's bars (y264_aq_matte_cand): the frame's
     * candidates, which axes were noisy, their levels, and the bars taken;
     * sized like la_fade, which the fade-slot _Static_assert bounds */
    struct la_matte { long key; int cand[4], noisy, bars[4]; float lvl[2]; } la_matte[256];
    int      la_have_prev;
    pixel   *la_fin_prev_lr;    /* lowres of the previously *finalized* frame (the
 * pre-flash reference for the 1-frame flash test) */
    int      la_have_prev_fin;  /* a frame has been finalized (finalize-side prev) */
    const void    *lrh_lr;      /* yah264_encoder_lowres_hint for the next encode call */
    const int32_t *lrh_di;
    double   sc_rhist[3];       /* the jump test's: the last finalized frames' prev/intra ratios, newest first */
    long     sc_prev_ic;        /* the floor test's: the last finalized frame's intra sum, -1 = none */
    int      sc_rn;
    pixel   *la_anchor_lr;      /* lowres of the previously typed anchor */
    pixel   *la_anchor_hp[3];   /* its source half-pel planes */
    int      la_anchor_have;
    /* Previous anchor pair's ANCHOR-leg MV field (lowres quarter-pel): the
 * colocated temporal seed for the next pair's lowres ME (motion
 * propagation -- tracks accelerating/zoom motion a from-zero search
 * cannot reach). Cleared at IDR anchors (chain restart). */
    int16_t *la_anchor_mvx, *la_anchor_mvy;
    int      la_anchor_mv_have;
    int      la_anchor_poc;     /* POC of the previously typed anchor */

    /* B-frame lowres pair seeds: each
 * typed B gets a lowres MV field vs the previous anchor (leg[LR_LEG_ANCHOR])
 * and vs its future anchor (leg[LR_LEG_NEXT]), computed at the future
 * anchor's la_finalize. Stashed at pop (fullres qpel) into bseed_pend, then
 * buffered per reorder slot like bmotion[], scaled to the coded B's actual
 * ref POCs into bseed_cur at code time (b-pyramid legs vary). */
    int16_t *bseed_pend[4];     /* l0x, l0y, l1x, l1y; nmb each */
    int      bseed_pend_valid, bseed_pend_poc0, bseed_pend_poc1;
    int16_t *bseed[8][4];
    int      bseed_valid[8], bseed_poc0[8], bseed_poc1[8];
    int16_t *bseed_cur[4];      /* scaled to the coded B's refs, attached to f */
    /* Measurement only (Y264_BLATE_STAT, t1): the pair legs' per-MB lowres
 * COSTS carried beside the MV seeds -- [0] l0 d_inter, [1] l1 d_inter,
 * [2] own-frame d_intra. Allocated only when the stat is armed. */
    int32_t *bseedc_pend[3];
    int32_t *bseedc[8][3];
    int      cur_bseed;         /* reorder slot being coded (-1 = none) */
    int      la_brun;           /* push-side length of the current B run */
    int      badapt_on;         /* adaptive B placement active */
    int      anchor_seq;        /* non-pyramid: anchors coded since the IDR */
    double  *la_prop_a, *la_prop_b;  /* chain-propagation scratch (nmb each) */

    /* B-frame reorder buffer: pictures held until their future anchor arrives. */
    int      bframes;           /* configured B-frames between anchors */
    pixel   *bplane[8][3];      /* buffered B source planes (display order) */
    /* mb-tree Phase-A memo carried out of the lookahead ring with a buffered B
 * (stolen by pointer-swap at buffering time): while the B sat in the ring
 * its slice was memoized against the SAME bracketing anchors it is coded
 * with, so Phase A's per-call re-ME of every buffered B (the one source
 * class the ring memo could never cover) is a pure cache hit. */
    struct mbt_memo bmbt[8];
    int      cur_wp_vote;       /* the coded frame's la_entry wp_vote, -1 none */
    struct la_entry *cur_la_en; /* ring entry being coded by encode_frame_core
 * (NULL on the legacy no-lookahead path); lets
 * the B-buffering site steal the entry's memo */
    /* Reference-B mb-tree (Y264_MBT_BREF). Propagate leaf -> ref B ->
 * anchor and give the reference B its own offset field; anc[] holds only
 * is_anchor entries, so without this leaves deposit straight onto anchors
 * and the reference B is in the graph nowhere. Promoting it to a
 * propagation TARGET needs its lowres to persist for the whole walk --
 * buffered B's are downscaled on demand into a per-thread temp because they
 * are otherwise only SOURCES, but anc[].lr is read as a reference plane by
 * every source that brackets onto it. */
    pixel   *blowres[8];        /* persistent lowres per buffered B (ref-B target) */
    int32_t *bdintra[8];        /* its lowres intra estimate, kept at buffering so
                                 * mb-tree reads it instead of re-estimating */
    int      bdintra_valid[8];
    int      lr_intra_pen;      /* the lowres intra penalty (lr_intra_penalty) */
    int8_t  *bmbtree_off[8];    /* that B's own mb-tree offset field */
    int      bmbtree_valid[8];
    int      bpoc[8];           /* buffered B POC */
    int      bdisp[8];          /* buffered B display index (input order) */
    long     bpush[8];          /* buffered B lookahead push index (gpq key;
 * 0 = unknown -> CPU path) */
    int      bmotion[8];        /* buffered B lowres motion score (adaptive ME) */
    int      btdiff[8];         /* buffered B lowres |tdiff| EWMA x256 (psy calm gate) */
    int      cur_lr_motion;     /* motion score of the frame being encoded */
    int      bflat[8];          /* buffered B's la_entry.flat */
    int      cur_flat;          /* that of the frame being encoded */
    int      cur_lr_tdiff;      /* |tdiff| EWMA x256 of the frame being encoded */
    int      lr_tdiff_ewma;     /* chained at ARRIVAL order (deterministic) */
    int      nbuf;              /* number currently buffered */
    int      cur_disp;          /* display index of the frame being emitted */
    /* Display indices of finalised frames, in coding order, as a FIFO the
     * caller drains. A muxer needs this and had no way to get it: a call can
     * emit an anchor plus several B's, so a caller pairing output packets with
     * input timestamps in arrival order gets every B-frame's timestamp wrong.
     *
     * It is a FIFO rather than a per-call list because a frame's NAL and its
     * finalisation are decoupled: the deferred-NAL contract lets an entropy
     * emit still be in flight at the next call, which appends it ahead of that
     * call's own frames. So a call can finalise five frames and append four
     * NALs, and the fifth belongs to the next call's output. Draining by packet
     * count rather than by call keeps the two in step. */
    int      emit_disp[128];
    int      emit_count;
    yah264_frame_stats_t fstats[128];       /* yah264_encoder_frame_stats FIFO (build_slice_prep fills) */
    int      fstats_count;
    pthread_mutex_t fstats_mx;              /* frame threads fill it while the caller drains */
    yah264_zone_t *zones;                   /* yah264_encoder_set_zones, sorted by first; NULL = none */
    int      nzones;
    yah264_frame_force_t *forces;           /* yah264_encoder_set_frame_forces, sorted by disp; NULL = none */
    int      nforces;
    _Atomic int oom;                        /* a frame lost its records: every encode call fails */
    int short_mem;                          /* an allocation failed: the reason, if a call then fails */
    int      force_fail;                    /* a forced type the lookahead could not place:
 * frame number + 1, checked by the next encode call */
    double   crf_max;                       /* param.crf_max, 0 = unset (resolved at open) */
    int      crf_pre_qp;                    /* base QP the rate factor chose, before the VBV raised it */
    double   ratetol;                       /* param.ratetol / Y264_ABR_TOL, always > 0 */
    /* CAVLC below High: |level| cap that keeps level_prefix <= 15 (9.2.2.1),
 * 0 = none. Fixed at open and handed to the quantiser through each frame, so
 * encoders in one process never share it. */
    int      lev_max;
    /* --weightp, resolved once at open: 0 off, 1 the frame-level
 * estimate, 2 the refined estimate plus a duplicate list-0 slot. */
    int      weightp;
    /* Mode 2's search oracle. The duplicate slot predicts from a reference the
 * slice already carries, so a search against that reference's plane scores
 * the two slots identically and the ref-index bits then settle it against
 * the duplicate every time. The weight has to be visible to the SEARCH, and
 * the reference plane cannot be pre-weighted for it: the recon has to stay
 * the decoder's arithmetic (interpolate, THEN weight) and pre-weighting
 * swaps that order. The SOURCE is inverse-weighted instead -- one plane per
 * instance, written at prep out of the source picture alone, read by the
 * duplicate slot's searches and by nothing else, and never by anything that
 * reconstructs. Source pixels only, so it is as invariant as the rest of
 * the prep. */
    pixel   *wp_osrc;
    size_t   wp_osrc_n;
    int      mbt_oracle_idx;    /* mb-tree replay probe: prepared record index
 * for the imminent mbt_resolve (-1 = none) */

    /* Per-emitted-frame reconstruction callback (coding order). Lets a caller
 * capture every frame's recon, including reordered B's. */
    void   (*recon_cb)(void *ud, const yah264_picture_t *rec, int disp_index, int depth);
    void    *recon_ud;

    int qp;
    int chroma_qp;
    /* Resolved rc.qp_min / rc.qp_max / rc.qp_step: the bounds every rate
 * control clamps its coded QP into, and the largest QP move it may make
 * between consecutive frames of one type. Resolved once at open from the
 * param's zero-as-unset values to 0, 51 and 4 -- the bounds and the step
 * the encoder used as literals before 2026-09-16, so the defaults are
 * byte-identical. */
    int qp_min, qp_max;
    double qp_step;
    /* 1 = param.profile_idc named a profile and the stream obeys it, so the
 * SPS may assert the matching constraint_set flag. Derived profiles assert
 * nothing beyond what they always did. */
    int profile_forced;
    /* Set when yah264_encoder_headers has already opened the first access unit
 * (it emits the AUD before the parameter sets, which is where 7.4.1.2.3
 * puts it). The first slice then skips its own opener; every later picture
 * opens its own. */
    int au_opened;
    /* 1 = this encoder runs the tight DPB window and no staircase width,
 * because a forced level can't hold the wide one */
    int stair_narrow;

    /* --- HRD (B-hrd, --nal-hrd). The declared Annex C model, and the ledger
 * that keeps it true. It is deliberately a SECOND ledger beside vbv_fill:
 * the rate control's buffer counts a picture's slice bits and clamps at
 * both ends, because that is what it needs in order to steer, while a
 * receiver's buffer counts every byte of the access unit -- start codes,
 * parameter sets, SEI, filler -- and a receiver's buffer does not clamp,
 * it fails. Padding decided off the steering ledger would pad to the
 * wrong schedule. All of it is written on the API thread at NAL-append
 * time, in coding order, which is what makes it deterministic. */
    int      hrd_on;            /* 0 none, 1 vbr, 2 cbr (mirrors param.nal_hrd) */
    int      hrd_filler;        /* pad each access unit up to the constant rate */
    double   hrd_bitrate;       /* the CODED BitRate[0], bit/s */
    double   hrd_cpb;           /* the CODED CpbSize[0], bits */
    double   hrd_rate_pic;      /* bits the channel delivers between two removals */
    double   hrd_fill;          /* declared occupancy at the next removal instant */
    unsigned hrd_init_delay;    /* this segment's own initial_cpb_removal_delay */
    unsigned hrd_full_delay;    /* the delay a FULL buffer implies, 90 kHz */
    int      hrd_tpp;           /* clock ticks per coded picture: 2, or 1 for fields */
    long     hrd_pic;           /* coded pictures whose AU has been opened */
    long     hrd_anchor_tick;   /* tick of the buffering period in force */
    long     hrd_disp_base;     /* display index of this segment's first picture */
    size_t   hrd_au_bytes;      /* bytes appended into the access unit being built */
    /* the declared arrival schedule (C.1.2), seconds on this segment's clock:
 * removal of the buffering period in force, and initial arrival and final
 * arrival of the last access unit opened. A mid-stream buffering period
 * declares the delay these leave it (C.3). */
    double   hrd_tr_nb, hrd_tai, hrd_taf;
    unsigned hrd_bp_init, hrd_bp_off;   /* the delay and offset in force */
    double   hrd_tr_cur;                /* removal time of the access unit just opened */
    long     hrd_late;                  /* pictures whose last bit arrived after their removal */
    long     tp_unfit;                  /* pass-2 pictures that underflowed the shadow buffer */
    long     tp_past;                   /* pass-2 pictures coded past the last record */
    double   tp_shadow;                 /* a decoder's buffer, emptied after an underflow */
    int      tp_shadow_on;
    int      tp_split;                  /* the stats are a section the GOP splitter wrote */
    long     hrd_last_idr;              /* display index of the last key (IDR or open key), -1 none */
    double   hrd_c51[4];                /* last slice bits at QP 51 per type: I, P, B, an intra frame's second field */
    double   hrd_key_ic;                /* the last key's lowres intra cost, 0 unknown */
    long     hrd_ic_disp[64];           /* popped lookahead entries' lowres intra cost, */
    long     hrd_ic_val[64];            /* by display index mod 64 */
    long     hrd_pend_key;              /* display index of the last key popped, -1 none */
    /* the reserve's view of the lookahead, read once per picture */
    long     hrd_pf_disp;               /* the picture it was read for, -1 none */
    int      hrd_pf_fld;
    long     hrd_pf_d;                  /* pictures to the next key */
    double   hrd_pf_kic, hrd_pf_cic;    /* lowres intra cost of the next key, of this picture */
    int      hrd_qfloor[3];             /* per type, the base QP the next frame starts from, -1 none */
    long     hrd_qfloor_at[3];          /* display index of the frame that set it */
    int      hrd_f0_intra;              /* the current frame's first field was intra */
    int      hrd_flat;                  /* re-coding at QP 51 without macroblock offsets */
    int      hrd_skip;                  /* and with every inter macroblock that can be skipped */
    int      nal_measure;               /* 0 write NALs; 1 count them; 2 only charge the AU */
    size_t   nal_measure_bytes;
    uint8_t *nal_measure_buf;
    size_t   nal_measure_cap;
    long     hrd_pad_bytes;     /* filler written, for the diagnostic line */
    /* The filler payload's own buffer. It cannot share e->rbsp: the padding is
 * written from inside the access-unit opener, which runs while e->rbsp still
 * holds the slice the caller is about to append. One picture period of
 * arrival is the bound on a single pad, because the occupancy it is paying
 * down never exceeds the buffer. */
    uint8_t *hrd_pad;
    size_t   hrd_pad_cap;

    /* Single-pass ABR rate control (rc.method 1). A reactive controller adjusts
 * a running base QP each frame to track the target average bitrate, using the
 * previous frame's (bits, QP) as a complexity estimate and pulling back a
 * running buffer error. Inactive (abr_on 0) leaves the constant-QP path. */
    int      abr_on;
    double   abr_qp;            /* running base QP (fractional) */
    double   abr_target_bpf;    /* target bits per frame */
    double   abr_cum_target;    /* cumulative target bits so far */
    double   abr_cum_actual;    /* cumulative actual bits so far */
    struct rc_bmodel bm_abr;    /* ABR bits per unit rceq per frame type (I/P/B): k = the
                                 * scale, have = calibrated or seeded, meas = a real
                                 * calibration replaced the open-time seed (the
                                 * pipeline's first measurement snaps; the burst lag
                                 * would drag a bad seed across ~2x more frames),
                                 * qp = the accounted-QP regime, read only by the
                                 * Y264_RCP_LAG guard */
    int      abr_rf;            /* the rate-factor ABR allocation model (param.rc.abr_model);
 * resolved once at open */     /* per-type scale has been calibrated at least once */
    int      abr_rf2;           /* the rate-factor model on the CRF path (mb-tree on) */
    /* The rate-factor ledger (rate.c, "The RF2 model"): the qscale at
 * which the frames coded so far would have spent their target is
 * rfm_work / rfm_owed. Kept in OUR qscale convention, 2^((qp-12)/6). */
    double   rfm_work;          /* sum of bits * qscale(accounting QP) */
    double   rfm_owed;          /* sum of per-frame target bits */
    double   itrk_qp, itrk_wt;  /* decayed P base-QP track, for mid-stream I frames */
    int      last_anchor_type;     /* -1 until the first non-B is decided */
    double   last_ref_qp[2];     /* coded QP of the last two non-B frames, for B */
    double   slew_ref[3];        /* per type: the previous decide's slew-limited
                                  * equation QP (rf2 reads type 1 only) */
    int      slew_set[3];        /* slew_ref[t] holds a value, which may be negative */
    double   rt_owed_end;        /* a live retarget's fast-slew window ends when rfm_owed passes this; 0 = none */
    int      rt_done;            /* a live retarget happened: the references go by their flags, not their sign */
    /* the slope refit after a large live step (rate.c, rc_fit_step) */
    int      rt_fit;             /* armed: a step of more than 3x waits for its frames */
    unsigned rt_fit_seq;         /* the first decide under the new target */
    double   rt_fit_k;           /* the last slope fitted */
    double   rt_fit_qa, rt_fit_ba;   /* the last group measured: mean QP and bits */
    int      rt_fast;            /* frames left on the short-memory ledger after a large step */
    double   rfm_drop;           /* owed bits the short memory took out of rfm_owed: the ledger's age still counts them */
    int      rt_fit_skip;        /* entries left between a QP move and the group measured after it */
    struct { unsigned seq; int disp; int8_t type, f2, cut, intra, pin; int16_t fqp; double bits; } rt_hist[256];
    int      rcp_last_disp;      /* the frame of the last rate decision (field pairs share one) */
    /* frames whose rate-control entry was committed on an earlier-coded
     * frame's bits, waiting for their own (rate.c, rcp_fill) */
    struct rt_own { int disp; unsigned seq; int8_t type, f2, cut, intra, pin; int fqp; double rs, pred; } rt_own[64];
    int      rt_own_n;
    int      rt_pin_base;        /* the last anchor's rate-control QP was clamped to [1, 51] */
    double   rt_shadow;          /* every coded frame's bits at its rate scale, kept apart from the
                                  * ledger: cum_actual plus the uncommitted slots' bits equals it */
    unsigned rt_fit_b0, rt_fit_b1, rt_fit_lo;   /* group B's first frame and end; the older point's first frame */
    int      rt_fit_bset, rt_fit_b1set;   /* group B has begun; its end is known */
    int      rcp_cur_cut;        /* the key being coded is the content's scene cut */
    unsigned rt_hn;              /* frames accounted into rt_hist (wraps harmlessly past RT_HIST) */
    int      last_ref_n;         /* how many of last_ref_qp hold a value */
    struct rc_bmodel bm_rf2kc; /* A5b: per-type EMA of contrib / decide complexity
                                * (in-flight prediction); have = meas */
    double   blur_csum, blur_cwt;   /* per-frame model: the decayed complexity
                                     * blur its rate factor runs on, so a
                                     * near-black opening's tiny C cannot
                                     * poison the ledger */
    double   abr_fps;

    /* Constant rate factor (YAH264_RC_CRF). Sets each frame's QP from crf plus a
 * complexity term relative to a per-frame-type running geometric-mean
 * reference, so quality is constant and simple frames get more bits. */
    int      crf_on;
    double   crf;               /* target rate factor (rc.rf) */
    double   crf_qcomp;         /* complexity compression (--qcomp, 0.6);
 * under 2-pass it is Y264_TP_QCOMP, which
 * yah264_2pass_stat_weight also reads */
    double   crf_cblur;         /* blurred anchor (P) complexity, absolute */
    int      crf_cblur_init;
    /* CRF under mb-tree is open loop and mb-tree's offsets are mean negative,
 * so the base QP carries a fitted level and frame-rate term
 * (rc_set_qp_crf); the level is uniform, so the cross-frame differential
 * (static gets more, motion less) survives. */
    double   mbtree_mean_off;   /* mean mb-tree QP offset of the frame being coded (<=0) */

    /* VBV (leaky-bucket buffer model). Layered on top of the base QP: raises it
 * when the buffer would underflow (frame too big), lowers it when the buffer
 * is near full. vbv_fill is the current buffer occupancy in bits. */
    int      vbv_on;
    struct rc_knobs rck;        /* rate-control tunables, resolved at open */
    struct rc_buffer vbv;       /* rate = bits added per frame (maxrate / fps), size =
                                 * capacity, fill = committed occupancy */
    /* the declared handoff occupancy (param.rc.vbv_seg_join) */
    double   vbv_seg_h;
    /* yah264_encoder_vbv_handoff: the instance codes vbv_exit_n frames and the
 * segment after it assumes vbv_seg_h, so the limit steers the exit to it.
 * vbv_ndec counts VBV decides (the current one included); vbv_exit_k is the
 * most of a frame's refill the corridor assumes each later frame keeps
 * (vbv_exit_keep). */
    int      vbv_exit_n;
    /* capped CRF's forecast (rate.c, vbv_seg_wants). a cost is bits at qscale 1 of
     * the base QP */
    struct vbv_seg {
        long   to_key;          /* pictures left before the next key, the arriving anchor's burst included */
        long   to_end;          /* ...and before the end of a segment that hands its buffer on, 0 = none */
        double icost;           /* the arriving anchor's lowres intra cost */
        double ratio;           /* a later picture's cost over the key's, by the lookahead; < 0 = unknown */
        double key;             /* the last key's cost, both fields */
        double key_w;           /* ...per unit of its lowres intra cost */
        double floor;           /* lowest base QP of the next anchor after a key the buffer raised, 0 = none */
        double num, den;        /* decayed sum and count of the other pictures' costs */
        double run_num, run_den;    /* ...over a longer run */
        double last;            /* the last anchor's base QP */
        double p;               /* recent P frames' cost */
        int    easy;            /* P frames in a row far under it */
        int    bound;           /* the content outruns the cap */
    } vseg;
    int      vbv_ndec;
    double   vbv_exit_k;
    int      vbv_first_bound;   /* the first coded frame is still unbounded:
 * re-encode it against its measured size */
    int      vbv_cbr;           /* ABR target == maxrate: the buffer fills only as
 * fast as the target spends, so near-overflow must be spent down. Capped
 * VBR (maxrate > target) overflows harmlessly and must NOT spend up. */
    double   rc_cplx;           /* complexity of the frame being coded (shared) */

    /* 2-pass rate control (YAH264_RC_2PASS). Pass 1 codes at a fixed QP and appends a
 * per-frame (type, complexity, bits, coded-QP) record; pass 2 reads them,
 * allocates the target bits proportional to complexity^qcomp, and sets each
 * frame's coded QP directly (frame_qp returns it unchanged in pass 2). */
    int      tp_pass;           /* 0 off, 1 analysis, 2 final */
    FILE    *tp_fp;             /* pass 1: stats output */
    long     tp_nrec;           /* records written to tp_fp */
    int      tp_ended;          /* its "#end" line is written */
    int      tp_drop;           /* a picture with no record was dropped */
    struct tp_stat { int type; double cplx; double bits; int qp; int is_ref; } *tp_stats;
    int      tp_n, tp_idx;      /* pass 2: record count and cursor */
    double   tp_target;         /* pass 2: target total bits */
    double   tp_sum_cq;         /* pass 2: sum of complexity^qcomp */
    double   tp_rem_target;     /* pass 2: budget left for uncoded frames */
    double   tp_rem_cq;         /* pass 2: sum of complexity^qcomp of uncoded frames */

    /* Offline pass-2 plan: one global rate
 * factor bisected so the whole slice's modelled bits equal the target, I/B
 * qscales forced off the P qscale, and a BOUNDED runtime correction against
 * the plan's own expected-bits curve. A greedy remaining-budget split
 * instead has no frame-type relation (so it inverts the cascade) and no
 * bound (so it runs away). */
    int      tp_plan_on;        /* master gate */
    int      tp_corr;           /* runtime correction against the plan */
    int      tp_resolve;        /* correct by re-solving the remaining curve */
    double   tp_cplxblur;       /* complexity blur radius in frames, 0 = off */
    double   tp_ipf, tp_pbf;    /* qscale ip / pb factors */
    double  *tp_cost;           /* per record: QP-invariant cost, bits at qscale 1 */
    double  *tp_qrec;           /* per record: pass-1 qscale */
    double  *tp_q;              /* per record: planned qscale */
    double  *tp_qlo;            /* per record: lowest planned qscale, 0 = free */
    double  *tp_elo;            /* [n+1] modelled bits of floor-bound records before i */
    double   tp_lact, tp_lmod;  /* actual / modelled bits of floor-bound frames with content */
    int      tp_lcnt;           /* such frames landed */
    double   tp_lact3[3], tp_lmod3[3]; /* the same per frame type */
    double  *tp_elo3;           /* [3][n+1] tp_elo per frame type */
    double   tp_lastq[3];       /* per type: last floor-bound qscale decided, 0 = none */
    double   tp_uact, tp_umod;  /* actual / modelled bits of low-evidence frames with content
                                 * while the floor is off */
    int      tp_ucnt;           /* such frames landed */
    int      tp_ufar;           /* their bias has read TP_UFAR or more once warm */
    double   tp_slast;          /* the last budget scale the plain correction or its overspent
                                 * hold applied, 0 = none; the floored path leaves it */
    double  *tp_ebits;          /* [n+1] modelled cumulative bits before record i */
    struct tp_stat tp_next[2];  /* pass 2: the next GOP's first records (#next) */
    int      tp_n_next;
    double   tp_join, tp_exit;  /* pass 2: the splitter's join levels, bits; 0 = none */
    double   tp_key;            /* pass 2: the next GOP's key at its planned size, bits */
    double   tp_spare;          /* pass 2: what this frame may spend, its plan included; -1 = no cap */
    double  *tp_resv;           /* [n+1] under a VBV: occupancy record i needs at QP 51 */
    double  *tp_nkey;           /* [n] the first key after record i at its planned size */
    double   tp_resv_cur;       /* the reserve the frame being coded leaves */
    int      tp_hold_end;       /* held over all its frames to the level it ends at */
    double  *tp_slack;          /* [n+1] what records i.. give the buffer back at QP 51 */
    double   tp_slack_cur;      /* ...from the record after the frame being coded */
    double   tp_fill_gap;       /* coded frames' real size against their prediction, at a decide */
    double   tp_fps;            /* records (pictures) per second, for the drift band */
    int      tp_nacc;           /* frames accounted so far */
    double   tp_actual;         /* bits coded so far (committed) */
    double   tp_framing;        /* pass 2: framing bits of the frames accounted */
    double   nal_framing;       /* bytes written that are not slice payload */
    double   nal_framing_seen;  /* nal_framing at the last rcp_fill */
    double   nal_emu, nal_emu_seen; /* slice emulation-prevention bytes, the same way */
    double   tp_ebsum;          /* modelled bits of those frames at their coded QP */
    double   tp_kact, tp_kmod;  /* actual / modelled bits of the frames the bias is read on */

    /* Deterministic fixed-lag RC feedback (always on for ABR / 2-pass / VBV;
 * docs/rate-control.md). Lets ABR/2-pass ride the frame pipeline:
 * a frame's QP decision reads the committed ledger plus PREDICTIONS for
 * the in-flight frames; actuals commit on a schedule keyed purely to
 * decide order (a burst pops right after the next anchor's decision), so
 * output is identical at every thread count and engagement level. */
    int      rcp_on;            /* abr_on || tp_pass || vbv_on */
    struct rcp_pend {
        int8_t  type, is_ref, dropped, filled;
        int8_t  held;           /* raised by the --nal-hrd hold: off the plan's model */
        int8_t  rc_type;        /* the rate-control type: an I frame's second field is coded P, quantised I */
        int8_t  cut;            /* a scene cut the detector found (an I frame) */
        int8_t  tight;          /* decided in a serial-tight VBV burst: pops at
 * fill (the warm-phase schedule), so the next
 * decide reads its ACTUAL bits */
        int     fqp;            /* coded QP at decide (accounting model input) */
        int     casc;           /* the frame type's offset in fqp */
        int     base_qp;        /* e->qp at decide (predecided-fallback restore) */
        double  dcq;            /* the frame-DC term inside base_qp (abr_dc_on), 0 otherwise */
        double  acc_qp;         /* RF2 accounting base: the P-domain QP the decide
 * was current at (an anchored I: the last P base,
 * not its own track-derived QP); see the base-domain note in encoder.c */
        double  rceq;           /* ABR: rate-compressed complexity at decide */
        double  cplx;           /* pass-1 stat complexity */
        double  cq;             /* pass 2: complexity^qcomp share */
        int     tp_rec;         /* pass 2 plan: stats record index, -1 if none */
        double  pred;           /* predicted bits at decide */
        int     disp;           /* the input frame decided */
        int8_t  f2;             /* the second field of a frame */
        int8_t  own_filled;     /* this frame's own bits are in */
        int8_t  qlo, qhi;       /* the QP bounds in force on it */
        int8_t  pin;            /* its coded QP sits on a bound, or its base was clamped */
        double  rs;             /* the rate scale its bits carry into the ledger:
 * 1, times r for each live retarget that lands
 * after its decide (the frame was decided at the
 * old rate, so its error carries over as a share
 * of it, as every frame before it does) */
        double  vpred;          /* VBV-model predicted bits at decide (virtual
 * buffer advance; error == VBV model error) */
        double  vcplx;          /* VBV-model complexity (lowres intra sum) */
        double  icost;          /* a key's lowres intra cost */
        int     crf_qp;         /* the base QP before the buffer raised it */
        double  bits;           /* actual coded bits (valid when filled) */
        double  framing;        /* stream bits around them: slice start codes
 * and NAL headers, and the parameter-set / SEI /
 * delimiter / filler NALs written since the
 * previous fill */
        double  emu;            /* the slices' emulation-prevention bits */
        unsigned seq;           /* decide sequence number */
        /* Capacity: one entry per frame decided and not yet accounted. At the
 * zero-lag schedule that is one burst (<= 8) plus the next anchor plus
 * a W2 pending, which 24 covers. Under Y264_RCP_LAG the
 * ring holds up to K bursts at once, so it is K*8 + the W2 pending, and
 * an entry that does not fit is silently not pushed -- which would
 * slide every later fill onto the wrong frame rather than fail loudly.
 * stair_run_burst drains on the same bound as a second line of defence. */
    } rcp[Y264_STAIR_K * 8 + 8];
    int      rcp_head, rcp_n;   /* FIFO of decided-but-unaccounted frames */
    _Atomic unsigned rcp_seq;   /* decide counter. Atomic for ONE reader: the
 * arrival-side stair_ready warm check runs
 * before the serial_done handshake while the
 * driver's chain decides increment it; the
 * warm threshold is monotonic and long past
 * by the time a chain can be in flight, so
 * the racing read's VALUE is stable -- the
 * atomic is for the memory model, not the
 * schedule. */
    unsigned rcp_anchor_seq;    /* seq of the newest non-B decide (pop key) */
    unsigned rcp_anchor_hist[Y264_STAIR_K];
                                /* the last K non-B decide seqs, newest first.
 * Y264_RCP_LAG n pops against the anchor n
 * decides back, so the lag is a coding-order
 * fact rather than "whatever has finished".
 * Reset at open only: a decide sequence is
 * monotone across IDRs like rcp_seq itself. */
    int      rcp_predecided;    /* entries already pushed for frames a bailed
 * prep hands back to the serial path */
    double   rcp_bcplx[8];      /* buffered B lowres complexity (at arrival) */
    int      rcp_posti_left;    /* CRF+VBV: anchors still to go serial after a raised intra */
    double   rcp_arr_cme;       /* arriving frame's lowres complexity */
    int      rf2_opened;        /* RF2 opening applied (rf2_open_qp) */
    int      rfm_open_fb;       /* the opening came from the intra fit (no lookahead fit) */
    int      rf2_cold;          /* this instance opened cold (rfm_open_qp ran), not from a carry */
    int      rf2_open_key;      /* the opening I is still to be kept out of the ledger */
    double   rf2_luma;          /* the anchor's mean luma over coded black, 8-bit scale (rf2_dark);
                                 * 0 = unmeasured, and stale outside a cold opening's window */
    int      rf2_unpred;        /* the opening read unpredictable and not dark */
    double   rf2_iratio;        /* the opening window's median lowres inter/intra cost (rf2_open_iratio) */
    double   rf2_cme;           /* the opening fit's median lowres cost, as read */
    int      vbv_joined;        /* capped segment that assumed the handoff occupancy at its start, not a measured one */
    double   vbv_jpk;           /* a joined segment's highest modeled occupancy so far, bits */
    double   rfm_open_ioff;     /* the opening I's offset under the intra fit's level */
    double   rfm_open_work, rfm_open_owed; /* the ledger once the opening frame is counted; owed < 0 until then */
    int      rfm_open_left;     /* pictures of the opening frame still to count */
    double   rfm_rec_work, rfm_rec_owed; /* the ledger decayed over about a second (rfm_recent) */
    int      rfm_rec_state;     /* rfm_recent: 0 armed, 1 has cut the ledger, 2 off */
    int      rfm_rec_jump;      /* the next anchor follows the ledger whole */
    double   rfm_rec_lost;      /* the work rfm_recent has cut, restored when it turns off */
    double   rfm_rec_qcut;      /* the ledger qp rfm_recent first cut from */
    /* yah264_encoder_rc_share: the rate-factor ledger shared by concurrent
 * per-GOP instances of one encode (NULL = this instance's own). */
    struct yah264_rc_shared *rc_shared;
    int      rc_shared_seeded;  /* this instance's opening went into it */
    double   rcp_cur_cme;       /* complexity for the frame being decided */
    /* The VBV model's complexity input is the arrival-captured lowres INTRA
 * sum (pure source energy) -- NOT the cme min(intra, inter), which
 * collapses to ~0 on static/noise content (a 3 Mbit sparkle anchor read
 * cme ~tiny: the model went blind exactly where VBV must see). Captured
 * and plumbed alongside cme at every decide site. */
    double   rcp_bcvi[8];       /* buffered B lowres intra sum (at arrival) */
    double   rcp_arr_cvi;       /* arriving frame's lowres intra sum */
    double   rcp_cur_cvi;       /* VBV complexity for the frame being decided */

    /* VBV under the pipeline (always;
 * docs/rate-control.md). The buffer ledger e->vbv_fill
 * advances ONLY on actuals (at pops); decides see a virtual buffer that
 * charges each in-flight entry a conservative r_hi * vpred. The per-burst
 * fallback trigger (rcp_vbv_gate, at anchor arrival on the API thread with
 * everything drained -- pure function of decided state) sets rcp_vbv_tight:
 * a tight burst runs the serial K=0 schedule (stair/fpipe disengaged,
 * rc_waits forced, entries pop at fill), i.e. exact serial VBV behavior. */
    int      rcp_vbv_tight;     /* current burst decides on actuals, serially */
    /* Pipelined VBV bits models, in the lowres decide-complexity domain.
 * bm_rvbv: per type; first calibration snaps, later EMA (have = meas). Its
 *   k is num/den, decayed sums of bits*qscale and of complexity. Its qp[] is the EMA of the ACCOUNTED coded QP, the regime
 *   the scale is calibrated at: the model cannot extrapolate far below it (a
 *   static-content scale calibrated at skip-all QPs under-predicts a low-QP
 *   frame 40x), so pipelined B decides floor their QP at qp - VBV_QPD (rate.c) --
 *   serial feedback recovers per frame; a flying burst must not dive blind.
 *   Its cplx[] is the content regime: the burst gate goes tight when a coming
 *   frame jumps VBV_CJUMP past it (the missed-cut / fade-end shape).
 * bm_rvbvs: the SHARED cross-type scale (serial's shape) in slot 0: a regime
 *   shock (a 1 Mbit IDR at a missed cut) snaps it up, so the very next B's
 *   clip prediction inflates too. Predictions use max(per-type, shared) --
 *   per-type accuracy in steady state, shared shock propagation at shifts
 *   (conservative near the constraint). */
    struct rc_bmodel bm_rvbv, bm_rvbvs;
    double   rcp_vbv_shock;     /* decaying max of recent accounted overshoot
 * ratios (bits/vpred), floor 1: the clip
 * multiplies its prediction by it, so after a
 * regime shock the model is only trusted as
 * far as it has recently earned. ~1 in steady
 * state (no effect); decays 0.7/account. */
    double   rcp_vbv_bshock;    /* capped CRF on a pool: decaying max of how
 * far bounded frames' first builds came out over
 * their decide's prediction, before the raise
 * re-priced it; the gate's second walk */
    int      rcp_vbv_bstight;   /* the burst is serial on that walk alone */

    /* PAFF (--tff / --bff). `fields` is 0 for frame coding, 1 top-field-first,
 * 2 bottom-field-first. Each input frame is then coded as TWO pictures, and
 * fld_pic / fld_parity / fld_second say which one is being coded right now:
 * a field picture is a stride-doubled view of the same frame planes starting
 * at its parity's first row. fld_hmb is the field's height in macroblocks
 * (half the frame's, which is why a field sequence pads to an even number of
 * macroblock rows). pvmul is the vertical border multiplier those views need
 * (see plane_alloc). */
    int fields;
    int fld_pic, fld_parity, fld_second;
    /* PAFF: the FRAME's type, which is what rate control answers to -- a
 * frame's type applies to its pair. It differs from the coded slice type in
 * exactly one place, the second field of an I frame: that field is CODED as
 * a P field, because it predicts from the first, but it is half of a key
 * picture and the whole GOP predicts from it, so it is quantised as the
 * intra field it replaces. -1 outside a field pair, where the two are the
 * same thing. */
    int fld_rc_type;
    int fld_hmb;
    int pvmul;
    /* PAFF: this field picture's per-macroblock AQ / mb-tree offsets. One field
 * macroblock row covers two frame ones, so the frame-indexed arrays cannot
 * be handed to a half-height picture directly; these hold the two averaged
 * down, rebuilt per coded field. NULL when the frame array is. */
    int8_t *fld_aq, *fld_mbt;

    int frame_num;
    int idr_pic_id;
    int poc;
    int ref0_poc;               /* POC of the list-0 reference (past anchor) */
    /* PAFF: and its frame_num, which a field list needs and a frame list does
 * not -- every entry of a field list is named by a PicNum derived from the
 * frame_num behind it. Maintained wherever ref0_poc is. Meaningless while
 * ref_navail is 0. */
    int ref0_fn;
    /* PAFF: how many reference FRAMES stand behind the current picture on the
 * ring path (the pyramid counts its DPB instead). Zero right after an IDR,
 * which is the case a field list has to see: the second field of an IDR
 * frame has nothing to predict from but its own first field, and the
 * single-reference list0 would otherwise hand it the previous GOP's
 * pointer. */
    int ref_navail;
    int ref1_poc;               /* POC of the list-1 reference (future anchor) */
    int anchor_fn;              /* frame_num of the most recent anchor (for B frames) */

    /* Scratch RBSP buffer (pre-emulation) and the Annex-B output buffer. */
    uint8_t *rbsp;
    size_t   rbsp_cap;
    uint8_t *out;
    size_t   out_cap;

    /* Worst case per call. At depth 2 it is a deferred prior emit + ONE
 * drained staircase burst (anchor + up to 8 stashed B NALs) + this call's
 * own serial output -- drain(9) + flush_buffered_p(7) + the IDR (1) + a W2
 * pending (1) = 18, which 24 covers.
 *
 * Width K retires up to K bursts in ONE call (the terminal flush, and any
 * site whose meaning is "nothing may be in flight past here"), so the drain
 * term is K*9 = 27 at K=3 and the ceiling is 36. This is a real API-visible
 * bound, not a formality: a 24-entry array is hit exactly by three
 * bframes-7 bursts, and with no bounds check append_nal writes through
 * nal[24] into nal_count itself, so the encoder silently returns a short
 * stream with a success code. append_nal refuses past the end; this is
 * sized so it never has to.
 *
 * Every term above counts PICTURES, and --slices makes a picture N NAL
 * units, so the array is allocated at open as 48 * nslices (plus the
 * parameter sets, the SEI and the delimiter, which ride the same call as
 * the IDR). Heap rather than a member for that reason alone: the bound is
 * no longer a constant. */
    yah264_nal_t *nal;
    int           nal_cap;
    int           nal_count;

    int64_t frame_count;
    int     headers_done;

    /* In-frame row-wavefront pool (NULL unless the wavefront width is >1). Separate
 * from CLI GOP-parallelism (--threads) to avoid N*N oversubscription. The
 * first frame runs serial (wf_warmed=0) to initialise every lazy static
 * cache (CPU detect, config, tables) on one thread before any parallel frame
 * touches them -- otherwise those idempotent first-writes trip TSan. */
    struct ntp_pool *pool;
    struct y264_gpq *gpq;       /* per-push Phase-A leg batching (Y264_GPU_PHASEA,
 * gpu.h): the chain submits SEARCHQ legs at push,
 * the walk/warm consume fields frames later. */
    int              wf_warmed;
    /* --nr (nr.h). `nr` is the running estimate, owned by the driver and
 * touched only under nr_mx. A frame gets a ring slot at prep: a frozen copy
 * of the offsets and one tally line per macroblock row, which its analyze
 * fills and then marks done; the next prep folds every done slot in coding
 * order. At one thread that order is the encode itself, so the output
 * repeats; with more, which frames have finished by a given prep is
 * scheduling, which the threaded rule allows. */
    struct y264_nr  *nr;
    struct y264_nr_slot *nr_ring;
    int              nr_intra, nr_inter;
    int              nr_seq, nr_fold_next;
    int              nr_gate_q8;
    pthread_mutex_t  nr_mx;
    /* --mcstf (mcstf.h): the pre-filter queue in front of the lookahead,
 * NULL when off. */
    struct y264_mcstf *mcstf;

    /* Thread-scaled clamp: the floor of every mini-GOP's lag (row-gate margin and
 * vertical MV clamp), computed once at open from height_in_mbs and the pool width by
 * stair_lag_for (encoder.c) -- the standard device for bounding an
 * inter-thread MV range. Never
 * below Y264_STAIR_LAG (motion.h), the tested-sound floor -- see the soundness
 * note on yah264_stair_lag_for. Fixed for the life of one encoder_open,
 * so same config + same --threads always gives the same value (single-run
 * determinism); a DIFFERENT --threads may legitimately choose a different
 * value and therefore different bits, which is permitted by policy
 * (docs/plan.md).
 * Each picture's MV bound follows from its lag (mbcode.h, stair_mvy_max). */
    int              stair_lag;
    int              stair_capped;  /* 0: no frame pool, so no bound */
    int              cur_lag;       /* stair_lag, or more for far motion or with nothing in flight */
    int              mv_xlim_q, mv_ylim_q;   /* Table A-1 MV range for sps.level_idc, qpel */

    /* The pool width this open WILL build, resolved before the pool itself
 * because dpbp_open's sizing rule (and therefore the width-engagement
 * predicate it reads) runs earlier in encoder_open than ntp_pool_create.
 * 0 or 1 means no pool. A pool that then fails to come up leaves this
 * standing but zeroes rcp_lag, so nothing runs wide with no pool. */
    int              wf_width;

    /* The rate-control burst lag (Y264_RCP_LAG) as this instance
 * actually applies it -- the env value when this
 * configuration could ever run a wide ring, 0 when it could not.
 * Resolved once in encoder_open from STATIC configuration only (env,
 * params, pool width), never from runtime engagement state, so bits stay
 * a function of (input, config, --threads) and single-run determinism at
 * a fixed thread count holds. See stair_wide_capable in encoder.c. */
    int              rcp_lag;
    /* capped CRF may overlap bursts; its burst gate decides each time (vbv_lag_for) */
    int              vbv_lag;

    /* W2 emit-overlap (env Y264_W2, on whenever there is a pool). Frame N's entropy emit runs on
 * a background thread (bg) concurrent with frame N+1's analyze. Recon never
 * reads entropy output, so emit can trail; only the deferred NAL-append + RC
 * accounting wait on it. Two snapshot gens ping-pong: analyze writes the
 * shared e-> grids as usual, then the emit-read grids are copied into gen[g]
 * and the trailing emit reads from there, freeing the next analyze to clobber
 * the shared grids. Off by default -> the whole pipeline is bypassed and the
 * serial path stays byte-identical. */
    int      w2_on;
    ntp_bg_t *bg;
    int      w2_gen;                 /* next gen index to use (toggles 0/1) */
    struct w2_gen {
        int8_t  *nnz[3];
        int8_t  *i4mode;
        int     *mbcbp;
        int16_t *mvx, *mvy, *mvx1, *mvy1;
        int8_t  *refidx, *refidx1;
        int16_t *mvdx, *mvdy, *mvdx1, *mvdy1;
        uint8_t *mb_tr8;             /* NULL unless transform8x8 */
        int8_t  *aq_off;            /* per-MB AQ QP offset (NULL unless AQ on) */
        int8_t  *mbtree_off;        /* per-MB mb-tree QP offset (NULL unless mb-tree) */
        uint8_t *rbsp;              /* this gen's pre-emulation bitstream buffer */
    } gen[2];
    /* The one in-flight (or just-analyzed) frame awaiting emit + append + RC. */
    struct w2_pending {
        int active;
        y264_emit_job_t *job;
        y264_frame_t f;             /* emit's private frame (grids -> gen) */
        y264_bs_t    bs;            /* CAVLC writer / CABAC header writer */
        y264_cabac_t cb;            /* CABAC arithmetic engine (unused for CAVLC) */
        struct slice_hdr hdr;       /* this picture's header, written per slice */
        struct slice_map sm;        /* what each slice cost, filled by the emit */
        int cabac, geni;
        uint8_t *rbsp;              /* gen[geni].rbsp (bitstream to append) */
        uint8_t *bs_start;          /* bs.start captured for the size computation */
        int ref_idc, nal_type;
        int disp;                   /* display index, for the timing SEI: the
 * append happens a frame after the analyze,
 * so e->cur_disp is the NEXT picture's by then */
        int rp;                     /* this picture is an --open-gop recovery point;
 * carried for the same reason disp is */
        /* deferred RC accounting (mirrors emit_frame's tail) */
        int rc_type, rc_qp, is_ref;
        double rc_bits_qp;         /* frame_qp(type,is_ref) captured for account */
        double rc_cplx;
    } pipe;

    /* Frame pipeline: the two non-reference sibling B leaves
 * of a bframes>=3 mini-GOP encode concurrently as jobs on the SHARED
 * multi-frame pool, each with fully private frame state (rec/grids/
 * colmv/cabac/bitstream). Created
 * lazily the first time a leaf pair engages, so GOP-parallel CLI workers
 * that never hit one stay lean.
 * fp_state: 0 = unresolved, 1 = ready, -1 = unavailable (small pool / OOM /
 * env off at open). */
    int                fp_state;
    ntp_bg_t          *fp_bg;       /* drives the second leaf; first runs inline */
    struct fpipe_leaf *fp_leaf[2];

    /* Staircase: the reference-frame staircase.
 * A mini-GOP's P anchor and its buffered B's encode as concurrent jobs on
 * the ONE shared multi-frame pool, each B row's CLAIM gated on the anchor's
 * published CONSUMABLE rows (analyzed + deblocked + border-extended +
 * hpel-built + colmv-committed). Bits are governed ONLY by the env-gated fixed list-1 vertical
 * MV clamp (thread-count-invariant); the concurrency engages
 * opportunistically and never changes output. State/ctx in encoder.c.
 * st_state: 0 = unresolved, 1 = ready, -1 = unavailable. */
    int                st_state;
    struct stair_ctx  *st;

    /* Decoupled lookahead thread: the
 * per-frame lookahead chain (push-time lowres analysis, the deferred
 * finalize, the anchor/B-pair lowres ME) runs on ONE dedicated thread in
 * push order; the API thread pads + enqueues and every consumer read of a
 * chain output blocks on the producing step first. Pure handoff of WHO
 * computes -- values and order are identical by construction. State/ctx
 * in encoder.c. la_prev_pushed is the chain-side "entry pushed just
 * before this one" (the finalize target), owned by whoever runs chain
 * steps (the la thread when engaged, the API thread otherwise/at flush). */
    int                la_th_on;
    /* Run the chain's tiny per-push parallel_fors on the calling thread
 * instead of fanning them into the pool: an off-driver chain on a small
 * frame. Per-open constant, and byte-identical either way. */
    int                la_inline;
    struct la_thread  *la_th;
    struct la_entry   *la_prev_pushed;

    /* computes the next anchor's mb-tree during this one's burst (mbt_ahead_launch) */
    struct mbt_ahead  *mbta;

    /* live control (yah264_encoder_control) and the status bookkeeping;
 * control.h */
    struct y264_ctl   *ctl;
};

static inline y264_mbsums_t *mbsums_at(yah264_encoder_t *e, long push)
{
    return push > 0 && e->mbsums_n ? &e->mbsums[push % e->mbsums_n] : NULL;
}

#endif /* YAH264_ENCODER_INT_H */
