/*
 * mbcode.h - closed-loop intra macroblock coding
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef YAH264_MACROBLOCK_H
#define YAH264_MACROBLOCK_H

#include "yah264.h"          /* YAH264_PART_*: the frame carries a resolved mask */
#include "../common/bitstream.h"
#include "cabac.h"
#include "../dsp/transform.h"
#include <pthread.h>
#include <stdint.h>

/* The picture-size class every size-gated default keys on, by the LONG side of
 * the picture: 1 = 720p (>= 1280), 2 = 1080p (>= 1920), 3 = 2160p (>= 3840),
 * 0 below. The long side, so the class follows the scan width a film was
 * mastered at: cinema-scope 1920x804 and 1280x536 sit with 1080p and 720p,
 * portrait 1080x1920 with 1080p, and every 16:9 size lands where its pixel
 * count already put it. */
static inline int y264_size_class(int w, int h)
{
    int l = w > h ? w : h;
    return l >= 3840 ? 3 : l >= 1920 ? 2 : l >= 1280 ? 1 : 0;
}

/* How many still-streaming references one slice's list-0 clamp can name (see
 * stair_clamp0_poc). The burst ring drains before it ever holds more than K
 * bursts, so at the moment an anchor preps at most K-1 of its predecessors are
 * still live, and that bound is a property of the ring, not of --ref.
 *
 * Plus the IMMEDIATE predecessor's reference B's, up to three in a run of 7,
 * which a deep list 0 reaches ahead of both anchors (they are coded after their
 * anchor, so they outrank it on FrameNum). Only the immediate predecessor's --
 * see the row-gate reasoning at encoder.c's stair_refbgate_elig.
 *
 * The set is therefore not "newest-first" in any meaningful sense -- a
 * reference B is NEWER than its own anchor -- and it is PACKED, which is the
 * only property the membership scan's early exit depends on.
 *
 * Deliberately declared here rather than pulled from encoder.h -- mbcode.h
 * is the encoder-facing side of the frame contract and does not include the
 * encoder's private header. */
#define Y264_STAIR_NREFB 3
#define Y264_STAIR_HOPS (2 + Y264_STAIR_NREFB)

/* Per-frame coding context. The encoder fills this, then calls y264_frame_encode
 * which writes the slice data and leaves the reconstructed frame in rec[]. */
/* colpoc: the low 14 bits of the colocated block's reference POC, -1 for none.
 * A reference is always near, so 14 bits name it in a stream of any length.
 * The flag marks a block that predicted from list 1 only. */
#define Y264_COLPOC_L1   0x4000
#define Y264_COLPOC_MASK 0x3fff

static inline int16_t y264_colpoc(int poc, int flag)
{
    return (int16_t)(poc < 0 ? -1 : (poc & Y264_COLPOC_MASK) | flag);
}

static inline int y264_colpoc_is(int colpoc, int poc)
{
    return ((colpoc ^ poc) & Y264_COLPOC_MASK) == 0;
}

/* signed distance from the stored POC to `poc` */
static inline int y264_colpoc_dist(int poc, int colpoc)
{
    int half = (Y264_COLPOC_MASK + 1) / 2;
    return ((poc - colpoc + half) & Y264_COLPOC_MASK) - half;
}

/* var16x16's two sums per macroblock of lookahead push `key`'s luma */
typedef struct { pthread_mutex_t mx; long key; uint32_t *v; } y264_mbsums_t;

/* the sums of push `key`, or NULL; a hit keeps the slot locked for the caller to unlock */
static inline const uint32_t *y264_mbsums_hold(y264_mbsums_t *s, long key)
{
    if (!s) return NULL;
    pthread_mutex_lock(&s->mx);
    if (s->v && s->key == key) return s->v;
    pthread_mutex_unlock(&s->mx);
    return NULL;
}

/* Row-band summary of the lookahead fields, built once per frame in
 * y264_frame_analyze and read-only for the whole macroblock loop.
 *
 * Every gate in the tournament that already consults coarser-than-macroblock
 * data re-derives it per macroblock, and none of the fields it reads changes
 * during the frame. A band verdict is therefore a property of the CONTENT, not
 * of lambda, which is the axis the per-block bounds of the two previous stages
 * failed on: a lambda-scaled bound is most generous exactly at the low rates
 * where a wrong verdict costs most.
 *
 * Only frame-constant inputs go in here. The previous band's skip fraction was
 * in the design and is NOT: under the wavefront the row above runs two
 * macroblocks ahead, so the band above is incomplete when the next band starts
 * and its counter would read differently at each thread count. */
typedef struct {
    int32_t lr_mean;      /* band mean of lr_seed_cost (lowres inter), P frames */
    int32_t lr_cov2;      /* population CoV^2 * 100 of lr_seed_cost over the band */
    int32_t cp_mean;      /* band mean of the pair legs' lowres inter cost, B frames */
    int32_t cp_cov2;      /* population CoV^2 * 100 of the same */
    int32_t ci_mean;      /* band mean of the pair legs' own lowres intra cost */
    int32_t prop_frac;    /* x256 share of the band whose mb-tree offset is negative */
    int32_t n;            /* macroblocks summarised (0 = nothing populated it) */
} y264_band_t;

typedef struct {
    const pixel   *src[3];      /* MB-aligned source planes (Y, Cb, Cr) */
    int            src_stride[3];
    pixel         *rec[3];      /* reconstructed planes, same geometry */
    int            rec_stride[3];
    const pixel   *ref[3];      /* list-0 reference (past anchor) = refs[0] */
    int            ref_stride[3];
    const pixel   *ref1[3];     /* list-1 reference (future anchor), B slices only */
    int            ref1_stride[3];
    /* Multi-reference list 0, most-recent-first; all share ref_stride. nref is
 * num_ref_idx_l0_active for this slice (>= 1). refs[0] == ref[]. For B
 * slices the list holds past references only (list 1 stays single-ref).
 * refs_poc gives each entry's POC, for implicit biprediction weights. */
    const pixel   *refs[16][3];
    int            refs_poc[16];
    int            nref;

    int slice_type;             /* 0 = I slice, 1 = P slice, 2 = B slice */
    /* PAFF. field_pic = 1 means this picture is ONE FIELD: src/rec/ref point at
 * that parity's first row and every stride is doubled, so the coder sees an
 * ordinary picture of half the height and is told nothing else about the
 * other field. What it does have to know is where the standard makes a
 * field picture differ from a frame one: residual blocks are written in the
 * field scan out of the field half of the CABAC context set, and the
 * deblocking filter drops intra HORIZONTAL macroblock edges from strength 4
 * to 3 and halves the vertical motion threshold. The halved vertical motion
 * range arrives through mv_ylim_q like any other level bound.
 * field_parity is 0 for a top field, 1 for a bottom field. */
    int field_pic, field_parity;
    /* 8.4.1.4, and the only thing a reference field of the OTHER parity costs
 * this coder. In 4:2:0 the two parities' chroma rows sit a quarter of a
 * chroma sample apart inside their own field grids, so a prediction that
 * crosses parity has to move chroma by that quarter where luma moves by
 * nothing. The correction is a constant per (this parity, that reference's
 * parity) pair -- 2 * (this - that), in the eighth-chroma units
 * y264_mc_chroma reads the vertical component in -- so it is resolved once
 * per slice onto the reference view and every motion-compensation site adds
 * it. Zero for every frame picture and every same-parity field, which is
 * what leaves progressive output untouched. 4:4:4 predicts chroma with the
 * luma filter and never reads these; field coding is 4:2:0 only. */
    int8_t cmv_l0[16];
    int8_t cmv_l1;
    int transform8x8;           /* PPS transform_8x8_mode_flag (I_8x8 allowed) */
    int weighted_bipred;        /* 1 = implicit weighted biprediction (idc 2) */
    /* PPS constrained_intra_pred_flag, and only where it can bite: an inter
 * neighbour then supplies neither reference samples nor an intra mode
 * predictor. 0 in I slices, where every neighbour is intra already. */
    int constrained_intra;
    int poc, poc_l0, poc_l1;    /* current / list-0-ref / list-1-ref POC, for WP */
    int wp_luma[16];            /* P slice: explicit luma weight active, per ref */
    int wp_w[16], wp_o[16];     /* per-ref luma weight and offset */
    int wp_denom;               /* shared luma log2 weight denom */
    int wp_strobe;              /* P slice: a weight lost to an older reference of the picture's brightness */
    float wp_shift;             /* picture mean minus ref 0's, in samples (0: not measured) */
    /* --weightp 2: the duplicate list-0 slot and the slot it duplicates, or -1
 * and -1 where this slice carries none. The two name the SAME picture, so
 * the motion search cannot tell them apart -- it would score both the same
 * and the ref-index bits would then settle it against the duplicate every
 * time. The search skips the duplicate outright and the choice is made once
 * the motion is settled, on the two predictions themselves (wp_pick). */
    int wp_dup, wp_dup_of;
    /* the bars a slot-0 duplicate was made for, as the sample lines at the
 * top and bottom and columns at the left and right they cover; all zero
 * otherwise. Their skip would predict through the weighted copy and move
 * them (wp_bar_plain in mbcode.c) */
    int wp_bar_px[4];
    int8_t wp_refmap[16];       /* refIdx -> reference picture, for 8.7.2.1 */
    int padded_w, padded_h;     /* reference picture bounds for MV clamping */

    /* Per-4x4 motion fields for MV prediction. refidx == -1 marks intra/unused.
 * The unsuffixed field is list 0; the *1 field is list 1 (B slices). */
    int16_t *mvx, *mvy;
    int8_t  *refidx;
    int16_t *mvx1, *mvy1;
    int8_t  *refidx1;
    /* Per-4x4 absolute mvd components (clamped), for CABAC mvd neighbour context.
 * The *1 fields are list 1. Cleared per frame; intra/skip blocks stay 0. */
    int16_t *mvdx, *mvdy, *mvdx1, *mvdy1;
    /* Co-located motion of the list-1 anchor (its list-0 field), for B direct.
 * colpoc holds each block's referenced-picture POC; direct_temporal selects
 * the slice's derivation (8.4.1.2.3 vs spatial 8.4.1.2.2). */
    int16_t *colmvx, *colmvy;
    int8_t  *colref;
    int16_t *colpoc;
    int      colframepoc;       /* POC of the frame the colmv field came from */
    int      direct_temporal;
    /* Whether the OTHER direct mode is legal for this slice, so --direct auto and
 * the Y264_DIRECT_SCORE=2 scorer can derive it safely. Temporal needs every co-located
 * reference resolvable in list 0; spatial always is. */
    int      direct_alt_ok;
    int      direct_auto;      /* Y264_DIRECT_AUTO armed and honoured for this slice */
    long    *dauto_acc;        /* where this frame's skippability counts go: the
                                * serial path's pending pair, or the owning
                                * stair burst's (summed at its drain). Atomic adds:
                                * the wavefront rows share it */
    int      mv_stride;

    /* Per-4x4-block non-zero-coefficient counts, for CAVLC nC context.
 * nnz[0] is luma (wmb*4 x hmb*4), nnz[1]/nnz[2] chroma (wmb*2 x hmb*2).
 * Cells are initialised to -1 meaning "outside the frame / unavailable". */
    int8_t *nnz[3];
    int     nnz_stride[3];

    /* Intra4x4 prediction mode of each luma 4x4 block (wmb*4 x hmb*4), used to
 * predict the mode of later blocks. I_16x16 macroblocks store DC (2). */
    int8_t *i4mode;
    int     i4mode_stride;

    int wmb, hmb;               /* frame size in macroblocks */
    /* Slices. The picture is cut into `nslices` independent slices on MB-row
 * boundaries: slice s owns rows [slice_row0[s], slice_row0[s+1]), so
 * slice_row0 holds nslices+1 entries and the last one is hmb. slice_y0[mby]
 * is the first row of the slice CONTAINING row mby, which is the form every
 * neighbour test wants. nslices 1 with both pointers NULL is one slice per
 * picture: mb_ytop stays 0 and every test below reads exactly as the plain
 * frame-edge test it replaced.
 *
 * mb_ytop is the per-macroblock mirror of slice_y0: the first MB row this
 * macroblock's slice owns. A neighbour is available when it is inside the
 * frame AND at or below mb_ytop -- slices are row-contiguous and the only
 * rows a macroblock reads are its own and the one above, so that one bound
 * is the whole of "outside the slice". mb_qp_pre publishes it, and resets
 * the mb_qp_delta prediction chain at each slice start, so every analyze
 * and emit path picks it up at the one call they all already make. Mutable
 * per MB like cur_qp: the wavefront hands each worker its own frame copy. */
    int nslices;
    const int     *slice_row0;
    const int16_t *slice_y0;
    int mb_ytop;
    /* Chroma format: cf_idc is chroma_format_idc (1/2/3); sub_w/sub_h are
 * SubWidthC/SubHeightC. Chroma MB is (16/sub_w) x (16/sub_h) samples =
 * cbw x cbh 4x4 blocks per component (cbw = 4/sub_w, cbh = 4/sub_h). */
    int cf_idc, sub_w, sub_h;
    int cbw, cbh;               /* chroma 4x4 blocks per MB, per axis */
    int subme;                  /* analysis level; <=8 = fast paths */
    int me_method, subpel;      /* --me and the subpel pattern, as the encoder was opened */
    int lev_max;                /* the encoder's CAVLC level cap (0 = none) */
    int partitions;             /* YAH264_PART_* mask, resolved at encoder_open:
 * which partition shapes this picture's mode decision
 * may try. Read per macroblock, never re-derived. */
    int slice_is_ref;           /* this picture is a reference (nal_ref_idc>0) */
    int trellis;                /* 0 = deadzone only (no RDOQ anywhere), 1 = at
 * commit (our default),
 * 2 = in every RD trial. */
    /* Exact zero-block screen in front of the skip probes: 1 on (the
 * default), 0 off, 2 on and cross-checked against the full probe (aborts on
 * a disagreement, prints fire counts at exit). Same output at every value. */
    int bskip_screen;
    /* HD parity stage 2, candidate 1: the PRE-ME B skip verdict, taken on the
 * RD floor rather than on a motion signal. A coded macroblock has to pay at
 * least its mb_type and cbp syntax, so no coded candidate can score below
 * lambda times that minimum rate; where the skip candidate's own distortion
 * already sits under that floor, the tournament's answer is settled and
 * every search after this point is spent confirming it. 0 = off, 1 =
 * non-reference B slices only, 2 = also reference B's the propagation guard
 * admits. b_preme_bits is the floor, in bits. */
    int b_preme_skip, b_preme_bits;
    /* HD parity stage 2, candidate 2: refuse the P sub-partition searches when
 * the 16x16 result is already this cheap in lambda units AND the lookahead
 * neighbourhood says the block is homogeneous and not a propagation source.
 * 0 = off. */
    int p_part_gate;
    /* HD parity stage 2, candidate 3: RD at most this many SATD survivors per
 * candidate set in the B tournament, by rank instead of by score. 0 = off,
 * i.e. every candidate inside the score threshold is RD'd. */
    int rd_surv_rank;
    /* On macroblocks inside the dark cut's region: the intra admission margin
 * (1/16 units; 0 = the shared one) and the B survivor rank (0 = the frame's
 * rd_surv_rank). See mb_dark_smooth. */
    int dark_iadmit, dark_surv;
    /* The early skip probes on those macroblocks run at the QP the dark cut
 * would have left them (dark_lift, in 1/16 of the cut; 0 = off). dark_dg is
 * the frame's gate on the cut, set by aq_analyze. See dark_skip_lift. */
    int dark_lift;
    float dark_dg;
    int fade;                       /* the lookahead's fade test held: no grain ramp */
    int vfade;                      /* its slow twin held: void stays in the grain share */
    int gbars[4], gbars_ok;         /* the lookahead's grain-share bars, noisy mattes in */
    double black;                   /* the coded black on this depth's scale: 0 at full range */
    float aq_s, aq_c;               /* aq_analyze's strength and centre, for the lift's cap */
    int dl_mbx, dl_mby, dl_l;       /* dark_skip_lift's last answer */
    int clift_720;                  /* 720p class at chroma offset -2: the probe lift applies */
    /* Band-level decisions, stage 4. band_c is the frame's [3*band] lookahead
 * aggregate array -- mean pair-leg cost, its CoV^2 x100, mean lowres intra
 * cost -- summarised at stash time and carried per buffered B. NULL when the
 * lookahead did not populate it, and then the band table's B columns stay
 * zero and every band rule below is inert. */
    const int32_t *band_c;
    /* The margin, in 16ths, by which a row band's lookahead intra cost has to
 * exceed its inter cost before the B intra SATD screen and the intra trial
 * are both skipped in that band. 0 = off. */
    int b_intra_band;
    /* The CoV^2 bound in hundredths below which a row band's pair-leg cost
 * field counts as uniform, and the B_8x8 quadrant gate plus its eight
 * searches are declined there. 0 = off. */
    int b8_band;
    int skor_key;               /* absolute display index; skip-oracle key only */
    int qp;                     /* frame base luma QP */
    int chroma_qp;              /* derived chroma QP for the base QP */
    /* PPS chroma_qp_index_offset, folded into every luma->chroma QP mapping
 * this frame makes (the quantiser's and the deblock filter's). 0 = the
 * default, where every mapping is the plain 8.5.8 table. */
    int chroma_qp_off;
    /* In-loop deblocking for this frame: `deblock_on` 0 writes
 * disable_deblocking_filter_idc 1 and runs no filter at all;
 * deblock_a / deblock_b are slice_alpha_c0_offset_div2 and
 * slice_beta_offset_div2 (-6..6), added DOUBLED to the edge QP before the
 * threshold lookup, as 8.7.2.2 requires. Both 0 = the shipped filter. */
    int deblock_on, deblock_a, deblock_b;
    int cur_qp;                 /* current MB luma QP (= qp unless AQ varies it) */
    int cur_chroma_qp;          /* current MB chroma QP */
    /* Quantiser-scaling QPs: the signaled QP plus QpBdOffset (= QP + 6*(BD-8)),
 * i.e. QP'Y / QP'C. Equal to cur_qp / cur_chroma_qp at 8-bit. The transform
 * quant/dequant kernels key their scaling off these; signaling (mb_qp_delta,
 * deblock) uses the un-offset cur_qp / cur_chroma_qp. */
    int cur_qp_scaled;
    int cur_chroma_qp_scaled;
    int chroma_w;               /* chroma's weight in RD distortion, Q8 */
    int8_t *aq_off;             /* per-MB luma QP offset from AQ (NULL = none) */
    int force_skip;             /* --nal-hrd: QP 51 didn't fit, so skip every macroblock that can */
    /* per-MB luma {sum, sum of squares} taken at prep by the psy gate's
     * pass, for the source plane *mbvar_src names (NULL = not taken): the AQ
     * pass reads it instead of measuring the same blocks again, when that
     * plane is still this frame's (another prep may have run since) */
    const uint32_t *mbvar;
    const pixel *const *mbvar_src;
    y264_mbsums_t *sums;        /* the slot that may hold this picture's sums, as push sums_key (NULL = none) */
    long sums_key;
    int8_t *mbtree_off;         /* per-MB luma QP offset from mb-tree (NULL = none) */
    /* Per-MB lookahead (lowres, vs this frame's ref0/anchor) MV, quarter-pel, as
 * an integer-search seed. NULL when no lookahead ran. Indexed mby*wmb+mbx.
 * P frames: ref0, and in a strobe the older references, scaled by distance. */
    int16_t *lr_seed_mvx, *lr_seed_mvy;
    int32_t *lr_seed_cost;      /* per-MB lowres inter SATD, the ME-gate oracle cost */
    /* B frames: lowres pair-MV seeds (fullres qpel, POC-scaled to this B's
 * actual list-0/list-1 refs), fed into the 16x16 predictor list the same
 * way the P seeds are. NULL when absent. */
    int16_t *lr_bseed_mvx0, *lr_bseed_mvy0, *lr_bseed_mvx1, *lr_bseed_mvy1;
    /* Measurement only (Y264_BLATE_STAT): the pair legs' lowres costs (l0 / l1
 * d_inter, own d_intra), unscaled lowres SATD units. NULL when absent. */
    int32_t *lr_bseed_c0, *lr_bseed_c1, *lr_bseed_ci;
    uint8_t *mbqp;              /* per-MB coded luma QP, for the deblock pass */
    uint8_t *mb_tr8;            /* per-MB: 1 if the 8x8 luma transform was used */
    float aq_strength;          /* variance-AQ strength (0 = off) */
    int   aq_abr;               /* AQ under a bitrate target (not CRF/CQP): mode 2's ABR gain */
    float aq_pull;              /* how far aq_analyze's centre moves from the frame mean to aq_anchor */
    float aq_anchor;            /* the absolute AQ anchor, in l (y264_aq_l) */
    float psy_rd;               /* psy-RD strength (0 = off, SSD-only) */
    int   psy4k;                /* the 2160p tier's cheaper psy-RD form (pre-ME skip bound) */
    int   size_class;           /* y264_size_class of the picture */
    int   uhdlite;              /* the 2160p size tier's tighter P and B intra admission */
    int stq;                    /* single-thread quality mode: at wf_width==1 the
 * speed trades (ME early-out family, PART early-term)
 * disengage -- single-thread has the speed margin
 * and needs the quality. Thread-variant output by
 * policy; t2+ byte-identical. */
    int   psy_lattice;          /* psy came from a CLASS GATE: run it inside the
 * Viterbi lattice (the measured-cheap form that
 * keeps the flat class); manual --psy-trellis /
 * --tune grain keep the greedy search whose
 * textured-class wins the lattice loses. */
    float psy_trellis;          /* psy-trellis strength (0 = off): reward AC-energy
 * retention in the RDOQ quant search (grain/detail) */
    int prev_qp;                /* QPY carried by the mb_qp_delta prediction chain */
    int last_qp_delta;          /* previous MB's mb_qp_delta (for CABAC context) */
    int qpd_coded;              /* set when the current MB coded an mb_qp_delta */
    /* Per-MB memo of the src-side psy texture energy (invariant across a MB's
 * RD candidates); keyed on (te_mbx,te_mby), -1 = unset. Values are a pure
 * function of src(mbx,mby), so the memo is byte-identical. */
    long te_src4, te_src8;
    float te_psyw;              /* psy weight with the dark-block boost, same key */
    /* The luma distortion terms of the reconstruction an inter trial just
 * made, taken from the trial's own contiguous buffer instead of re-read
 * from the frame: SSD against the source and both texture terms. Valid for
 * the macroblock at (te_rec_mbx, te_rec_mby) until the next distortion
 * read of it, which consumes it; -1 = none. */
    long te_rec_ssd, te_rec4, te_rec8;
    int te_rec_mbx, te_rec_mby;
    /* set around a winner's commit re-encode, which nothing prices: the
     * encode then leaves no distortion stash (te_rec_mbx -1) instead of
     * measuring the reconstruction's texture for it */
    int te_skip;
    int te_mbx, te_mby;
    /* Per-MB memo of the P searches' temporal seeds, per reference: a pure
     * function of (mbx, mby, ref) and frame-constant co-located state, asked
     * for again by every partition's search; ts_mbx -1 = empty. */
    int ts_mbx, ts_mby;
    uint16_t ts_have;
    int8_t ts_n[16];
    int ts_v[16][6];
    /* The intra admission screen's I_16x16 SATD search, handed to the intra
     * analysis that runs straight after it for the same macroblock (the
     * neighbours it predicts from cannot change in between). One-shot: the
     * analysis consumes it; i16s_mbx -1 = none. */
    int i16s_mbx, i16s_mby, i16s_cost, i16s_mode;

    /* CABAC: engine (NULL for CAVLC) and a per-MB cbp cache for context
 * derivation. mbcbp packs luma 8x8 cbp (bits 0-3), chroma cbp (bits 4-5),
 * luma-DC cbf (bit 8), chroma-DC cbf (bits 9-10); -1 means unavailable. */
    y264_cabac_t *cabac;
    int          *mbcbp;
    int           mbcbp_stride;

    /* Custom quantisation matrices (scaling lists), or NULL for the flat
 * default. When NULL the quant/dequant kernels take their fast/NEON path
 * and output is byte-identical to a build without CQM. */
    const y264_cqm_t *cqm;

    /* --no-mixed-refs: a P macroblock's partitions all search the reference
 * its 16x16 search chose. 0 = each partition picks its own (default). */
    int no_mixed_refs;

    /* In-frame row-wavefront pool (ntp_pool_t*), or NULL for serial. When set
 * and >1 thread, the pass-1 analysis loop runs on it; NULL = serial (default,
 * byte-identical). Kept as void* to avoid coupling this header to threadpool.h. */
    void *pool;
    /* This slice's ME half-pel context (const y264_hpel_ref_t*), so a wavefront
 * worker can install it (y264_me_set_hpel is thread-local) before motion
 * search. void* to avoid coupling this header to motion.h. */
    const void *hpel_ctx;
    int   hpel_n;
    int   hpel_stride;

    /* Staircase. Producer side:
 * row_done(ctx, mby) fires on the wavefront worker that completes the LAST
 * cell of each MB row of a P slice (rows complete in increasing order -- the
 * top-right dependency makes a row's last cell wait for the full row above), feeding
 * the trailing per-row consumability pipeline (deblock/borders/hpel/colmv).
 * row_tail(ctx) runs on that worker after the row's last cell is published;
 * set with row_done.
 * Consumer side: row_gate(ctx, mby) fires before the FIRST cell of each MB
 * row, so a B frame can block until the in-flight anchor has published
 * enough consumable rows. Both NULL by default (no cost beyond one branch).
 * stair_clamp: clamp this slice's list-1 vertical MVs to stair_mvy_max. Set
 * from the env gate + frame structure, never from the thread count. */
    void (*row_done)(void *ctx, int mby);
    void (*row_tail)(void *ctx);
    void  *row_done_ctx;
    void (*row_gate)(void *ctx, int mby);
    void  *row_gate_ctx;
    /* Non-blocking twin of row_gate for the multi-frame pool: "may row mby
 * start now?". Shares row_gate_ctx. When set, the analyze wavefront runs
 * gated (ntp_wavefront_gated) so a not-yet-ready row is never CLAIMED and
 * its worker serves another in-flight frame instead of blocking inside the
 * cell; row_gate stays as the blocking form for the serial fallback. Must
 * be monotonic per row (an atomic watermark read). */
    int  (*row_ready)(void *ctx, int mby);
    /* Row trace (Y264_VBV_ROWBRAKE_TRACE): per MB row,
 * [0, hmb) the pass-1 entropy estimate (x256) and [hmb, 2 hmb) the bits the
 * emit actually wrote. Allocated per picture by the frame prep, printed and
 * freed with the emit job. NULL = off. */
    int64_t *rb;
    int    stair_clamp;
    /* Clamp this slice's LIST-0 searches against the references whose
 * POC is in this SET (the possibly-in-flight recent anchors). A set rather
 * than one POC because width (Y264_STAIR_WIDE) can have several anchors
 * streaming at once, and at --ref > 1 more than one of them can be in the
 * same list 0. PACKED and newest-first: slot h+1 is populated only if slot h
 * is, so the membership test stops at the first -1 and an unpopulated set
 * costs exactly the one compare the scalar this replaced cost.
 * Like stair_clamp, a pure function of the env gates + frame structure. */
    int    stair_clamp0_poc[Y264_STAIR_HOPS];
    /* Thread-scaled clamp: the vertical qpel reach every site above
 * applies once stair_clamp / a stair_clamp0_poc hit fires. Mirrors
 * the lag this picture's row gate waits (frame_work.lag), never below
 * Y264_STAIR_MVY_MAX (motion.h). A pure function of the config, the thread
 * count and the lookahead's motion field, so the same encode reproduces
 * the same clamp and the same bitstream. */
    int    stair_mvy_max;
    int    mv_xlim_q, mv_ylim_q; /* the level's MV range in qpel (|mv| < lim), from the SPS level */
    /* --intra-refresh, P slices inside a sweep only (ir_on 0 everywhere else).
 * Macroblock columns [ir_lo, ir_hi) are coded intra in this picture; the
 * columns left of them are refreshed and may predict only from refreshed
 * area; the columns right of them are free. ir_refw[r] is how many luma
 * columns of list-0 reference r were refreshed in this sweep, 0 for none. */
    int    ir_on, ir_lo, ir_hi;
    int    ir_refw[16];
    /* Band-level decisions in the tournament. Both buffers are owned by
 * y264_frame_analyze for the length of one analyze call and are NULL
 * outside it; nothing in the emit half reads them. */
    const y264_band_t *bands;   /* [nbands], NULL = no table built */
    int     nbands;
    int     band_rows;          /* macroblock rows per band (Y264_BAND_ROWS) */
    /* Per-macroblock precompute of the P sub-partition gate's two interlocks,
 * one byte per macroblock: bit0 = the 3x3 lowres-cost neighbourhood is
 * dispersed, bit1 = the mb-tree offset says other frames read this one.
 * Both are pure functions of frame-constant lookahead fields, so this is
 * work elimination and not a decision: the gate's verdict is unchanged. */
    const uint8_t *gate_bits;   /* [wmb*hmb], NULL = compute per macroblock */
    /* --nr (nr.h). nr_off is this frame's FROZEN offset table, NULL = off;
 * nr_rows one tally line per macroblock row; nr_cur the current row's line,
 * set by mb_qp_pre in the worker's own frame copy; nr_done is stored 2 when
 * the frame's analyze has finished writing its lines. */
    const uint16_t *nr_off;
    struct y264_nr_tally *nr_rows, *nr_cur;
    int *nr_done;
    int rec_one;                /* out of memory: one record serves every macroblock */
    _Atomic int *oom;           /* the encoder's flag */
    /* A 16x16 luma SATD of (src, c4_pred) the caller has already paid for:
 * the transform-size pre-decision reads it instead of recomputing it when
 * it is handed the same prediction. Set just around the one call it
 * describes; NULL otherwise. */
    const pixel *c4_pred;
    int c4_val;
    /* The best J an RD trial has to beat, or < 0 when the trial runs to the
 * end; rd_aborted reports that it stopped early (its result is then
 * unusable and it lost). */
    double rd_abort;
    long rd_hdr_lb;             /* bits (x256) the trial's header codes at least */
    int rd_aborted;
} y264_frame_t;

/* a macroblock's coded QP from the frame's maps, without mb_qp_pre's side effects */
int y264_mb_qp(const y264_frame_t *f, int mbx, int mby);

/* write mb_qp_delta for a macroblock coded at cur_qp and advance the prediction
 * chain (f->prev_qp, f->last_qp_delta); the delta is wrapped into the legal range */
void y264_mb_qpd_cavlc(y264_bs_t *bs, y264_frame_t *f, int cur_qp);
void y264_mb_qpd_cabac(y264_cabac_t *c, y264_frame_t *f, int cur_qp);

/* Encode all macroblocks of the frame as intra (I_16x16 luma + intra chroma),
 * writing the slice_data to `bs` and filling rec[]. Thin wrapper over the
 * analyze/emit split below (kept for callers that don't overlap the two). */
void y264_frame_encode(y264_bs_t *bs, y264_frame_t *f);

/* Emit-overlap: y264_frame_encode split into two halves so the entropy emit
 * of frame N can run (on a background thread) concurrent with frame N+1's
 * analyze. y264_frame_analyze runs passes 1+1b (mode decision + reconstruction
 * + decision grids + the raster QPY chain), leaving rec[] ready to serve as a
 * reference, and returns a heap-allocated job describing what pass 2 must emit.
 * y264_frame_emit runs pass 2 (the bitstream) from that job and frees it. The
 * job owns the malloc'd records array; the caller must pass every job returned
 * by analyze to exactly one emit. */
typedef struct y264_emit_job y264_emit_job_t;
y264_emit_job_t *y264_frame_analyze(y264_frame_t *f);
void             y264_frame_emit(y264_bs_t *bs, y264_frame_t *f, y264_emit_job_t *job);

/* The same pass 2, one slice at a time: emits the macroblock rows slice `s`
 * owns and leaves the job alive, so a caller that writes a header and starts an
 * entropy coder per slice can drive the picture itself. The caller owns the
 * job either way and must end with exactly one y264_frame_emit_free; plain
 * y264_frame_emit is slice 0 plus the free, which is the whole picture while
 * nslices is 1. */
void             y264_frame_emit_slice(y264_bs_t *bs, y264_frame_t *f,
                                       y264_emit_job_t *job, int s);
void             y264_frame_emit_free(y264_emit_job_t *job);

/* Open encoders hold the recycled record-array cache: +1 at open, -1 at close;
 * the cache empties when the count reaches zero. */
void             y264_recs_cache_ref(int delta);

/* Resolve env-gated analyze lazy statics on the main thread before workers run
 * (called from yah264_encoder_open); keeps the analyze wavefront TSan-clean. */
void             y264_mb_warm_statics(void);
/* aq-mode 2's per-frame gain on the AQ strength (from the spread of the
 * frame's per-MB log2(variance + floor)), and the floors of that metric for
 * the anchored field (afloor) and for aq_analyze (bfloor). */
double           y264_aq_gain(double mean, double sd, int bpath, int abr);
double           y264_aq_dark(double mean, double var);
double           y264_psy_dark_gain(double mean, double var);
int              y264_aq_bright(double mean);
void             y264_aq_floor_lift(const pixel *p, int stride, int wmb, int hmb, float *vars);
int              y264_aq_grain(double mean, double var);
void             y264_aq_bars(const float *mean, const float *var, int wmb, int hmb, int bars[4]);
double           y264_aq_grain_share(const float *mean, const float *var, int wmb, int hmb,
                                     double black, int fading);
double           y264_aq_grain_share_in(const float *mean, const float *var, int wmb, int hmb,
                                        const int bars[4], double black, int fading);
int              y264_aq_matte_cand(const float *mean, const float *var, int wmb, int hmb,
                                    double black, int bars[4], float lvl[2]);
int              y264_aq_matte_same(const int a[4], const float la[2], const int b[4],
                                    const float lb[2], int k);
double           y264_src_bars(const pixel *src, int stride, int wmb, int hmb, int px[4]);
double           y264_aq_dark_gate(double bright_share, double grain_share, int fade);
/* the fade test's state, one per encoder instance (so per GOP when GOPs are
 * coded apart), fed every frame in display order with its 8-bit-scale mean */
typedef struct { double prev; int have, dir, run, hold; } y264_fade_t;
int              y264_aq_fade_note(y264_fade_t *t, double mean8);
int              y264_aq_void_fade_note(y264_fade_t *t, double mean8);
double           y264_aq_bfloor(int abr);
double           y264_aq_afloor(void);
/* l = log2(variance + floor) on the 8-bit scale, and the factor a coded
 * sample's variance is multiplied by to get there (1 at 8 bits) */
double           y264_aq_vscale(void);
double           y264_aq_l(double var, double floor);
float            y264_aq_lf(double var, double floor);
int              y264_rb_trace_on(void);

#endif /* YAH264_MACROBLOCK_H */
