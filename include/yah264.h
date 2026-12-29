/*
 * yah264.h - public API for the yah264 H.264/AVC encoder
 *
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This header is an independent work. It follows the general shape common to
 * C video-encoder APIs (a parameter struct, picture in, NAL units out) but its
 * text is original to this project. See CONTRIBUTING.md.
 */
#ifndef YAH264_H
#define YAH264_H

#include <stdint.h>
#include <stddef.h>
/* The sample width is a compile-time type INSIDE the encoder, so there are two
 * libraries -- an 8-bit one and a 10-bit one -- and a program may link both.
 * What this header no longer does is type the samples for the caller. There is
 * no public `pixel`: picture planes are void*, their stride is in samples, and
 * the width of a sample is whichever library you called. That is what lets one
 * yah264_picture_t serve both depths, and it is why the old failure mode -- a
 * 10-bit library loaded under a header that had typed `pixel` as uint8_t, so
 * every plane was read at half its stride -- cannot happen any more.
 *
 * WHICH library a call reaches is decided here, by the Y264_BIT_DEPTH this
 * header is compiled with: the 10-bit library's public names carry a `_10`
 * suffix and YAH264_API renames the calls. An external consumer sees no change
 * -- it writes yah264_encoder_open() either way -- and gets the right value
 * from pkg-config's Cflags (`yah264`, or `yah264_10`). A consumer that wants
 * BOTH libraries in one program is in the CLI's position: it compiles at 8 and
 * declares the suffixed entry points itself, which is what YAH264_API is
 * published for. yah264_bit_depth() still answers for a library linked by
 * hand. */
#ifndef Y264_BIT_DEPTH
#define Y264_BIT_DEPTH 8
#endif

#define YAH264_API_PASTE(a, b) a ## b
#define YAH264_API_EVAL(a, b)  YAH264_API_PASTE(a, b)
#if Y264_BIT_DEPTH == 8
#  define YAH264_API(name) name
#else
#  define YAH264_API(name) YAH264_API_EVAL(name, YAH264_API_EVAL(_, Y264_BIT_DEPTH))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if Y264_BIT_DEPTH != 8
#define yah264_version                  YAH264_API(yah264_version)
#define yah264_bit_depth                YAH264_API(yah264_bit_depth)
#define yah264_cpu_features             YAH264_API(yah264_cpu_features)
#define yah264_param_default            YAH264_API(yah264_param_default)
#define yah264_2pass_stat_weight        YAH264_API(yah264_2pass_stat_weight)
#define yah264_param_apply_preset       YAH264_API(yah264_param_apply_preset)
#define yah264_param_parse_cll          YAH264_API(yah264_param_parse_cll)
#define yah264_param_parse_mastering    YAH264_API(yah264_param_parse_mastering)
#define yah264_encoder_open             YAH264_API(yah264_encoder_open)
#define yah264_encoder_open_hw          YAH264_API(yah264_encoder_open_hw)
#define yah264_encoder_backend          YAH264_API(yah264_encoder_backend)
#define yah264_encoder_set_video_signal YAH264_API(yah264_encoder_set_video_signal)
#define yah264_encoder_headers          YAH264_API(yah264_encoder_headers)
#define yah264_encoder_encode           YAH264_API(yah264_encoder_encode)
#define yah264_encoder_get_recon        YAH264_API(yah264_encoder_get_recon)
#define yah264_encoder_set_recon_cb     YAH264_API(yah264_encoder_set_recon_cb)
#define yah264_encoder_frame_order      YAH264_API(yah264_encoder_frame_order)
#define yah264_encoder_set_zones        YAH264_API(yah264_encoder_set_zones)
#define yah264_encoder_set_frame_forces YAH264_API(yah264_encoder_set_frame_forces)
#define yah264_encoder_frame_stats      YAH264_API(yah264_encoder_frame_stats)
#define yah264_frame_thread_cap         YAH264_API(yah264_frame_thread_cap)
#define yah264_threads_auto             YAH264_API(yah264_threads_auto)
#define yah264_lookahead_delay          YAH264_API(yah264_lookahead_delay)
#define yah264_scan_shots               YAH264_API(yah264_scan_shots)
#define yah264_scan_idr_frames          YAH264_API(yah264_scan_idr_frames)
#define yah264_cutscan_open             YAH264_API(yah264_cutscan_open)
#define yah264_cutscan_push             YAH264_API(yah264_cutscan_push)
#define yah264_cutscan_flush            YAH264_API(yah264_cutscan_flush)
#define yah264_cutscan_close            YAH264_API(yah264_cutscan_close)
#define yah264_cutscan_lowres           YAH264_API(yah264_cutscan_lowres)
#define yah264_shotscan_open            YAH264_API(yah264_shotscan_open)
#define yah264_shotscan_push            YAH264_API(yah264_shotscan_push)
#define yah264_shotscan_finish          YAH264_API(yah264_shotscan_finish)
#define yah264_shotscan_idr             YAH264_API(yah264_shotscan_idr)
#define yah264_shotscan_shots           YAH264_API(yah264_shotscan_shots)
#define yah264_shotscan_close           YAH264_API(yah264_shotscan_close)
#define yah264_shotscan_signature       YAH264_API(yah264_shotscan_signature)
#define yah264_encoder_lowres_hint      YAH264_API(yah264_encoder_lowres_hint)
#define yah264_encoder_close            YAH264_API(yah264_encoder_close)
#define yah264_encoder_rc_state         YAH264_API(yah264_encoder_rc_state)
#define yah264_encoder_rc_import        YAH264_API(yah264_encoder_rc_import)
#define yah264_encoder_vbv_handoff      YAH264_API(yah264_encoder_vbv_handoff)
#define yah264_rc_shared_new            YAH264_API(yah264_rc_shared_new)
#define yah264_rc_shared_free           YAH264_API(yah264_rc_shared_free)
#define yah264_encoder_rc_share         YAH264_API(yah264_encoder_rc_share)
#define yah264_control_init             YAH264_API(yah264_control_init)
#define yah264_control_strerror         YAH264_API(yah264_control_strerror)
#define yah264_encoder_control          YAH264_API(yah264_encoder_control)
#define yah264_encoder_control_check    YAH264_API(yah264_encoder_control_check)
#define yah264_encoder_controls_applied YAH264_API(yah264_encoder_controls_applied)
#define yah264_encoder_status           YAH264_API(yah264_encoder_status)
#endif

#define YAH264_VERSION_MAJOR 0
#define YAH264_VERSION_MINOR 3
#define YAH264_VERSION_PATCH 0

/* Chroma sampling (planar Y, Cb, Cr).
 *
 * These are x264's CSP values for the three planar YUV formats this   [x264-ok]
 * encoder supports, so a ported constant gets you the format you asked for.
 * The numbering is deliberately SPARSE for that reason: the gaps are formats
 * we do not implement (I400, NV12/NV21, YV12/YV16, packed YUYV/UYVY/V210,
 * YV24, and the RGB family), and every one of them is REJECTED by
 * yah264_encoder_open rather than approximated. A ported csp therefore either
 * encodes the format you named or fails to open. There is no value that
 * quietly encodes something else.
 *
 * What is NOT adopted is the flag machinery layered on top of those values:
 * the mask, the vertical-flip bit and the high-depth bit. This encoder
 * implements none of them -- bit depth is a compile-time property here
 * (Y264_BIT_DEPTH). A csp OR-ed with a high-depth bit is not 4:2:0 to us, it
 * is an unknown value, and open fails. Do not mask; pass one constant. */
typedef enum {
    YAH264_CSP_I420 = 2,   /* 4:2:0 — chroma half-width, half-height */
    YAH264_CSP_I422 = 6,   /* 4:2:2 — chroma half-width, full-height */
    YAH264_CSP_I444 = 12,  /* 4:4:4 — chroma full-resolution */
} yah264_csp_t;

/* NAL unit types we emit (subset of ITU-T H.264 Table 7-1). */
typedef enum {
    YAH264_NAL_UNKNOWN  = 0,
    YAH264_NAL_SLICE    = 1,   /* coded slice of a non-IDR picture */
    YAH264_NAL_SLICE_IDR = 5,  /* coded slice of an IDR picture */
    YAH264_NAL_SEI      = 6,   /* supplemental enhancement information */
    YAH264_NAL_SPS      = 7,   /* sequence parameter set */
    YAH264_NAL_PPS      = 8,   /* picture parameter set */
} yah264_nal_type_t;

/* nal_ref_idc values. */
typedef enum {
    YAH264_NAL_PRIORITY_DISPOSABLE = 0,
    YAH264_NAL_PRIORITY_HIGH       = 3,
} yah264_nal_priority_t;

/* deblock_alpha / deblock_beta: the encoder picks the offset from the picture
 * size, -1 when the longer side is 1280 or more, 0 below, and 0 with psy off. */
#define YAH264_DEBLOCK_AUTO 100

/* chroma_qp_index_offset: the encoder picks it from the picture size: -4 when
 * the longer side is below 1280, -2 below 1920, 0 from there up, and 0 with
 * psy off. */
#define YAH264_CQP_AUTO 100

/* One output NAL unit. The payload lives in an encoder-owned buffer that stays
 * valid until the next call to the encoder. It is a complete Annex-B unit: a
 * start code (00 00 00 01) followed by the emulation-prevented RBSP. */
typedef struct {
    int      type;          /* yah264_nal_type_t */
    int      ref_idc;       /* yah264_nal_priority_t */
    size_t   size;          /* bytes in payload, including the start code */
    uint8_t *payload;       /* Annex-B bytes */
} yah264_nal_t;

/* A raw input picture. Planes point at caller-owned memory.
 *
 * void*, not a typed pointer: the sample width is the LIBRARY's, uint8_t for
 * yah264 and uint16_t (native-endian) for yah264_10, and one struct serves
 * both so that a program linking both needs one picture type and one dispatch
 * table. stride is in SAMPLES, never bytes, at either depth.
 *
 * Every sample must lie within the library's depth: 0..1023 for yah264_10,
 * in the low 10 bits of each uint16_t. The library doesn't check; a larger
 * value is outside what the encoder's arithmetic is written for. */
typedef struct {
    int       csp;          /* yah264_csp_t */
    int       width;
    int       height;
    int64_t   pts;
    void     *plane[3];     /* Y, Cb, Cr; samples of the library's own width */
    int       stride[3];    /* samples per row for each plane */
} yah264_picture_t;

/* ===========================================================================
 * PORTING x264 CODE? READ THIS FIRST.                                 [x264-ok]
 *
 * yah264_param_t does not share that encoder's numbering. Several fields take
 * values that are legal in both and mean DIFFERENT THINGS in each. Because
 * the ported value is always in range, the assignment compiles, the encode
 * succeeds, and you get a different tool than you asked for -- no error, no
 * warning, nothing in the bitstream to say so. You find out from the file size.
 *
 * NONE OF THIS APPLIES TO THE CLI, which is x264-compatible and maps  [x264-ok]
 * every flag onto the values below for you. The trap is the C API alone.
 *
 * There are two shapes of it.
 *
 * (1) OFF IS A NEGATIVE, NOT ZERO.
 *
 * Twenty fields in this struct read zero as "unset, pick the default", so
 * zero was never available to mean off. The other encoder spells both of
 * these off as zero. Use the constants and you cannot get it backwards:
 *
 *   scenecut        0 here = the default 40, its own aggressiveness. Its
 *                   --scenecut 0 = off. Off here: YAH264_SCENECUT_OFF.
 *
 *   sync_lookahead  inverted in BOTH directions. 0 here = auto (see the
 *                   field); its 0 = off. Negative here = off; its -1,
 *                   which is its auto value, = auto. Porting either value
 *                   gets you the other behaviour. Off here:
 *                   YAH264_SYNC_LOOKAHEAD_OFF.
 *
 * Any negative value means off, so a bare negative works as well as the
 * constant.
 *
 * (2) THE ENUMS CARRY THE OTHER ENCODER'S VALUES.
 *
 * rc.method, me_method, direct and csp use its numbering, and the cases it
 * has that this encoder does not are REJECTED by yah264_encoder_open instead
 * of being narrowed to something nearby. Every ported value either does what
 * it says or fails to open.
 *
 * A caller compiled against an ABI-version-0 header (the numbering before
 * that change) and linked against this one passes the old numbers and gets
 * the wrong tool -- the exact failure this numbering exists to remove,
 * pointed the other way. RECOMPILING IS MANDATORY, not optional. See
 * YAH264_ABI_VERSION below and docs/options.md.
 *
 * Two values are ours alone and are deliberately parked where no future
 * addition on that side can reach them:
 *
 *   YAH264_RC_2PASS (100)  it has no 2-pass rc method; it spells 2-pass as
 *                          ABR plus a stats-file read/write pair. Parked far
 *                          above its dense rc-method range so a fourth
 *                          method there cannot land on it.
 *
 *   YAH264_ME_AUTO (-1)    it has no auto; its me_method is always explicit.
 *                          Any non-negative home for auto is a seat its own
 *                          numbering might one day want (it already uses
 *                          0..4), so auto is negative -- which is also how
 *                          this struct already spells auto for subpel and
 *                          sync_lookahead.
 *
 * What still does not line up, and cannot be fixed by renumbering:
 *
 *   rc.rf   its rate factor is a float; this is a `double`, so porting a
 *           float CRF works. Double rather than float on purpose: assigning
 *           a float to it is exact. 0 means "CRF not armed" rather than its
 *           lossless --crf 0; that is the zero-as-unset convention of class
 *           (1), not a scale problem.
 *
 *   subme   NOT renumbered and NOT inverted. The scale runs the same
 *           direction as its subpel level (higher = slower, more RD) and the
 *           tiers line up. The only disagreement is at zero: 0 here is the
 *           library default 10, the SLOWEST setting, where its 0 is a real
 *           mode and its FASTEST. That is class (1) above -- zero-as-unset --
 *           shared with nineteen other fields, so it is left alone
 *           deliberately. Porting 0 for speed maximises effort. Ask for 1.
 *
 * Fields not listed agree at zero, or have no equivalent there.
 * =========================================================================== */
#define YAH264_SCENECUT_OFF        (-1)
#define YAH264_SYNC_LOOKAHEAD_OFF  (-1)

/* Bumped whenever the meaning of a value in yah264_param_t changes under a
 * caller. 0 = the original numbering; 1 = matched to the reference
 * encoder's numbering; 2 = runtime depth:
 * the public `pixel` typedef is gone, picture planes are void*, the recon
 * callback and the pre-scan carry a sample width, and the 10-bit library's
 * public names carry a _10 suffix. Source-compatible for a caller that never
 * named `pixel`; every caller must still recompile.
 *
 * 3 = the parameter struct declares its own size. `size` is the FIRST field of
 * yah264_param_t, yah264_param_default() fills it with sizeof(yah264_param_t),
 * and yah264_encoder_open() refuses a struct whose size is not the library's.
 * Source-compatible for every caller that goes through param_default, which is
 * every caller there is; the layout moved, so all of them must recompile.
 *
 * WHY THE FIELD EXISTS. A caller compiled against an older header hands the
 * library a struct in the older layout, and until ABI 3 the library read it as
 * the current one: every field after the first added one is some other field's
 * bytes. It opened, it encoded, and the only symptom was nonsense. The
 * in-process board on 2026-09-19 solved park_joy to CRF 42.7 at 55 Mbps
 * through an ffmpeg wrapper built one field behind the library, and timed the
 * encode at 32x slower than the reference encoder. Nothing in the loader catches this: the
 * soname matched and every symbol resolved. The refusal at open is the
 * tripwire that case had none of.
 *
 * 4 = the parameter struct grows: idr_pic_id_base and explicit_set (with its
 * YAH264_SET_* bits) are appended, and the live-control, status and HDR
 * metadata calls are new. A struct built against an ABI 3 header has the old
 * size, so yah264_encoder_open() refuses it; every caller must recompile.
 *
 * 5 = the parameter struct grows: lag_threads is appended.
 *
 * 6 = the parameter struct grows: no_mbtree is appended. A CRF caller that
 * sets rc.vbv_seg_join must now also call yah264_encoder_vbv_handoff on the
 * segment before it. */
#define YAH264_ABI_VERSION         6

/* rc.method. CQP/CRF/ABR carry x264's values. 2PASS is ours; see above.   [x264-ok] */
#define YAH264_RC_CQP              0
#define YAH264_RC_CRF              1
#define YAH264_RC_ABR              2
#define YAH264_RC_2PASS            100

/* me_method. DIA/HEX/UMH/ESA/TESA carry x264's values. AUTO is ours; see   [x264-ok]
 * above. ESA scores every whole-pel vector within the search range by SAD;
 * TESA does the same and re-ranks the best SAD candidates by SATD. */
#define YAH264_ME_AUTO             (-1)
#define YAH264_ME_DIA              0
#define YAH264_ME_HEX              1
#define YAH264_ME_UMH              2
#define YAH264_ME_ESA              3
#define YAH264_ME_TESA             4

/* cqm. Carries x264's values.   [x264-ok] */
#define YAH264_CQM_FLAT            0
#define YAH264_CQM_JVT             1
#define YAH264_CQM_CUSTOM          2

/* direct. Carries x264's values. Its NONE (0) and AUTO (3) are   [x264-ok]
 * not implemented and are refused by yah264_encoder_open rather than read as
 * spatial. */
#define YAH264_DIRECT_SPATIAL      1
#define YAH264_DIRECT_TEMPORAL     2
#define YAH264_DIRECT_AUTO         3   /* per slice, by the running skippability score (the default) */

/* partitions: the macroblock partition shapes the mode decision may try, as a
 * bitmask. These are OUR values, not another encoder's: a mask ported from
 * elsewhere selects the wrong shapes, so the CLI takes the names and a caller
 * ORs these constants. AUTO is negative because 0 is a real mask -- the empty
 * set, which codes every macroblock whole -- and so cannot double as unset. */
#define YAH264_PART_P8X8           0x01   /* P 16x8 / 8x16 / 8x8 split */
#define YAH264_PART_P4X4           0x02   /* P 8x4 / 4x8 / 4x4 sub-split (needs P8X8) */
#define YAH264_PART_B8X8           0x04   /* B 16x8 / 8x16 / 8x8 split */
#define YAH264_PART_I8X8           0x08   /* 8x8 intra prediction (needs transform8x8) */
#define YAH264_PART_I4X4           0x10   /* 4x4 intra prediction */
#define YAH264_PART_ALL            0x1f
#define YAH264_PART_NONE           0x00
#define YAH264_PART_AUTO           (-1)

/* Encoder parameters. Zero-initialise, then yah264_param_default. */
typedef struct {
    int size;               /* sizeof(yah264_param_t), written by
 * yah264_param_default(). Do not set it by hand and do not
 * copy it between builds: yah264_encoder_open() refuses a
 * value that is not this library's own sizeof, which is how
 * a caller built against a different include/yah264.h is
 * caught before it encodes rather than after (ABI 3). It
 * is first in the struct so the check reads a known offset
 * whatever else moves. */
    int width;
    int height;
    int csp;                /* yah264_csp_t */

    struct {
        int fps_num;        /* frame rate numerator */
        int fps_den;        /* frame rate denominator */
    } timebase;

    int threads;            /* THREAD BUDGET FOR THIS ENCODER INSTANCE.
 * 0 = auto (the library resolves it from the machine,
 * then clamps to what the picture can use), 1 = serial,
 * N = up to N. This is the only threading value a caller
 * needs to set. GOP-parallelism is NOT this: it is a
 * caller construct, several encoder instances fed
 * separate GOPs, and the CLI implements it.
 * yah264_threads_auto() reports what 0 resolves to on the calling thread. */
    int frame_threads;      /* in-frame row-wavefront threads (0/1 = serial). >1
 * runs pass-1 analysis on the wavefront (deterministic,
 * ~4-5x); the CLI budget-splits threads across GOP x
 * frame. Its output differs from serial by the
 * BD-neutral predecessor/WPP pricing (standard threading
 * trade), but is identical at any frame_threads >= 2. */
    int sync_lookahead;     /* decoupled-lookahead lead, x264's --sync-lookahead:   [x264-ok]
 * how many extra input frames the encoder buffers so
 * the lookahead chain can run AHEAD of the encode on
 * its own thread. Costs exactly that many frames of
 * latency (encode returns no NAL for the first
 * sync_lookahead calls) and never changes a bit.
 * 0 = auto: 0 unless the frame wavefront pool is wide
 * enough to run a lookahead chain against, then
 * bframes+1 (its own magnitude), or with a window under
 * bframes+3 the least that keeps the thread ahead (1 at
 * superfast, 2 at ultrafast).
 * OFF = YAH264_SYNC_LOOKAHEAD_OFF (any negative):
 * zero added latency, chain inline. NOT 0 -- this
 * is inverted against it in BOTH directions; see
 * the porting warning above the struct. */
    int keyint;             /* max frames between IDR keyframes (>= 1) */
    int keyint_min;         /* min frames between IDRs: a scene cut closer than
 * this to the last keyframe is not promoted. 0 =
 * auto (keyint/10). Clamped to [1, keyint/2+1].
 * See the note on the auto rule in encoder.c. */
    int scenecut;           /* adaptive-I aggressiveness, x264's --scenecut:   [x264-ok]
 * higher inserts more extra keyframes. 0 = library
 * default (40, its own).
 * OFF = YAH264_SCENECUT_OFF (any negative): no
 * adaptive cuts at all, only keyint places IDRs.
 * NOT 0 -- its --scenecut 0 is off, ours is the
 * default 40. See the warning above the struct. */
    int open_gop;           /* 1 = the periodic keyframe is a non-IDR I picture
 * carrying a recovery_point SEI: the DPB is not
 * flushed, POC and FrameNum continue, and the B
 * frames that precede the key in output order keep
 * referencing the anchor before it. Only the first
 * picture of an encode, and a keyframe a zone forced,
 * stay IDR -- an ADAPTIVE SCENE-CUT key becomes an
 * open one like any other, which at the default keyint
 * is the only key most short encodes have. A stream coded this way is one sequence
 * with one POC line from end to end, which is why the
 * CLI stops splitting it into per-GOP encoders.
 * Refused with `stitchable`, whose whole promise is a
 * cut point at every keyframe. */
    int bframes;            /* consecutive B frames between anchors (0 = none) */
    int ref;                /* P-frame list-0 reference count (1 = single ref) */
    int cabac;              /* 1 = CABAC entropy coding, 0 = CAVLC */
    int subme;              /* subpel/analysis level: higher = more
 * exhaustive RD, slower. <=8 enables the fast
 * SATD-partition path; >=9 does full RD per partition.
 * 0 = library default (max quality, i.e. 10).
 * The scale itself matches x264's subpel level   [x264-ok]
 * (same direction, tiers line up); only 0 differs,
 * and it is not renumberable -- its own 0 is its
 * FASTEST mode, ours is the library default 10.
 * Porting 0 for speed gets you maximum effort. Ask
 * for 1. See the porting warning above. */
    int subpel;             /* subpel refinement pattern (speed/quality knob,
 * independent of subme): -1 = auto (8-neighbour square
 * iterated to convergence, the max-quality default),
 * 1 = 4-point diamond, 2 = capped diamond (the capped
 * subme-7 tier, cheapest). Presets set this. */
    int me_method;          /* ME search method (the --me option), decoupled from
 * --preset: YAH264_ME_AUTO follows subme (hex at
 * medium/fast, UMH at slow+), else _DIA/_HEX/_UMH.
 * _DIA/_HEX/_UMH/_ESA/_TESA carry x264's   [x264-ok]
 * values. _ESA and _TESA search every whole-pel
 * vector within the UMH range (--merange,
 * Y264_UMH_RANGE). AUTO is negative because
 * it has no auto and every non-negative seat
 * belongs to its numbering. NOTE that auto is
 * therefore NOT zero: a param struct that skips
 * yah264_param_default asks for _DIA. */
    int badapt;             /* adaptive B placement (needs bframes + lookahead) */
    int direct;             /* B direct MV derivation: YAH264_DIRECT_AUTO (the
 * default: each B slice picks spatial or temporal by
 * the running count of macroblocks each derivation
 * would have made skippable; always spatial at
 * subme 1), _SPATIAL or _TEMPORAL to pin one. The values are x264's; its   [x264-ok]
 * NONE (0) is not accepted. */
    int transform8x8;       /* 1 = allow 8x8 transform + intra (High profile) */
    int partitions;         /* which partition shapes the mode decision may try:
 * an OR of YAH264_PART_*, or YAH264_PART_AUTO (the
 * default) to derive the set from the rest of the
 * configuration. Resolve it with
 * yah264_partitions_resolved(). */
    /* Three low-rate decision gates. At low bitrate most of a frame is a skip
 * and most of the tournament is spent confirming it, so each of these ends
 * a search earlier when the evidence already in hand settles the verdict.
 * All three are speed-for-bits trades. A zeroed struct spells every one of
 * them off, and yah264_param_apply_preset then turns on whichever the corpus
 * says that tier can afford: medium and above carry none of them, and the
 * presets below medium carry lr_settle. */
    int b_preme_skip;       /* B skip verdict before the motion search:
 * 0 = off, 1 = non-reference B slices, 2 = also
 * reference B's the propagation guard admits */
    int b_preme_bits;       /* the RD floor that gate reads, in bits (0 =
 * default) */
    int p_part_gate;        /* refuse the P sub-partition searches when the
 * 16x16 result is already this cheap in lambda
 * units and the neighbourhood is homogeneous
 * (0 = off) */
    int rd_surv_rank;       /* RD at most this many SATD survivors per B
 * candidate set, by rank (0 = off, RD every
 * candidate inside the score threshold). No effect
 * at subme 6 and below */
    int lr_settle;          /* end the lowres block search at its predictor
 * when that leaves under this much SAD per lowres
 * pixel (0 = off; see explicit_set). At subme 4 and
 * below, B frames' anchor searches ignore this and
 * lr_subgate, and at subme 1 without mb-tree every
 * search does */
    int lr_subgate;         /* skip the lowres subpel refine when the
 * whole-pel winner is under this much SATD per
 * lowres pixel (0 = off) */
    int mbt_depfloor;       /* refuse the mb-tree deposit where the block's
 * propagation fraction is under this many 256ths
 * (0 = off) */
    int b_intra_band;       /* skip the B intra SATD screen and the intra trial
 * in a row band whose lookahead intra cost exceeds
 * its inter cost by this margin, in 16ths
 * (0 = off) */
    int b8_band;            /* decline the B_8x8 quadrant gate and its eight
 * motion searches in a row band whose lookahead
 * pair-leg cost field is this uniform, in CoV^2
 * hundredths (0 = off) */
    int cqm;              /* quant matrices: YAH264_CQM_FLAT (0), _JVT (1, the
 * H.264 default lists) or _CUSTOM (2, the lists in
 * cqm_4x4/cqm_8x8 at the end of this struct). Any
 * matrix but flat needs High profile. */
    float aq_strength;      /* variance-AQ strength (0 = off, ~1.0 typical).
                             * Default 0.25, which is what every shipped non-CQP
                             * encode runs. encoder_open forces 0 at CQP. */
    int sei;                /* 1 = emit a settings SEI (unregistered user data) */
    int sar_num;            /* sample aspect ratio W:H (0 = unspecified/square) */
    int sar_den;
    int level_idc;          /* forced H.264 level*10 (e.g. 31 = 3.1); 0 = auto */
    float psy_rd;           /* psy-RD strength (0 = off, ~1.0 typical);
 * at subme 1 only 0 or not matters */
    float psy_trellis;      /* psy-trellis strength (0 = off; ~1.0-1.2 for grain) */
    int trellis;            /* RDOQ placement, x264-compatible: 0 = off (plain   [x264-ok]
 * deadzone quantiser everywhere), 1 = on the final
 * macroblock only, 2 = in every mode decision.
 * Default 1; the presets below faster set 0. */

    struct {
        int method;         /* YAH264_RC_CQP / _CRF / _ABR / _2PASS. The first
 * three carry x264's values; _2PASS is ours and   [x264-ok]
 * is parked at 100. Any other value fails
 * encoder_open. */
        int qp;             /* constant QP, 0..51 (_CQP). A real value: 0
 * means QP 0, not "unset". */
        double rf;          /* CRF target (_CRF), e.g. 23.0. Double rather than
 * x264's float so assigning its rate factor to   [x264-ok]
 * it is exact. 0 leaves CRF unarmed (zero-as-unset,
 * see the porting warning) where its --crf 0 is
 * lossless. */
        int bitrate;        /* target bitrate in kbit/s (_ABR) */
        /* ABR allocation model (_ABR only), default 0 = the shipped one:
 * since 2026-09-02 the CRF path plus a rate factor (the single-pass
 * design the reference encoder documents for mb-tree; without mb-tree it
 * falls back to the older per-frame complexity model). 1 selects the earlier rate-factor experiment
 * described below, kept for measurement.
 *
 * 1 selects a self-normalising rate factor for P, with I and B
 * anchored to the running non-B QP track. It is markedly better at
 * SPENDING a given bitrate -- the I/P/B split lands within a few percent
 * of the reference encoder's output where the default's I frames are 3.4x
 * too small, and the
 * ABR band measures a median -5.65% BD-rate -- and markedly worse at
 * HITTING it on one class of content: where the complexity signal
 * collapses (a near-black opening), the rate factor runs away and the
 * default's cruder swing limit is what absorbs that today. sintel reads
 * +24.5% over target at 900 frames.
 *
 * So it is opt-in rather than default: choose it when quality per bit
 * matters more than landing the target exactly. */
        int abr_model;
        int vbv_maxrate;    /* VBV peak bitrate in kbit/s (0 = off) */
        int vbv_bufsize;    /* VBV buffer size in kbit (0 = off) */
        /* --- composable VBV segments -------------------------------------
 * A caller that codes one continuous stream through one encoder leaves
 * this at 0: the buffer starts full.
 *
 * A GOP-parallel caller does NOT get that. It opens one encoder per GOP
 * and concatenates the bitstreams, so every segment would start its
 * buffer full while a decoder's is wherever the previous segment left
 * it. Setting this says "something precedes me in the output", and the
 * encoder starts the buffer at the handoff occupancy instead of full.
 *
 * Concatenation is then safe by induction where every segment leaves
 * the buffer at that level or above. An encoder doesn't know which frame
 * ends its segment, so a caller that sets this under a bitrate or under
 * CRF must also call yah264_encoder_vbv_handoff on the segment before.
 *
 * The level is therefore NOT a parameter. A caller that picked one
 * independently of the encoder could silently disagree with it, and a
 * disagreement is exactly the bug this exists to prevent. */
        int vbv_seg_join;       /* 1 = this segment follows another in the
 * output stream, so do not assume a full
 * buffer. 0 = starts the stream, or is the
 * whole stream. */
        /* The same composability question asked of the HRD clock. A coded
 * picture's cpb_removal_delay counts clock ticks since the start of the
 * buffering period in force, and a GOP-parallel caller's segments each
 * open one at their own first picture -- so the FIRST picture of a
 * segment has to count back into the segment before it, which is the one
 * number this encoder instance cannot know. The caller hands it over:
 * ticks from the last buffering period before this segment to this
 * segment's first picture, two per input frame. That is the previous
 * segment's first picture unless it opened one of its own at a scene-cut
 * IDR. 0 = this segment starts the stream. Every later picture counts from
 * this segment's own buffering period and needs nothing.
 *
 * A caller that learns the previous segment's last buffering period only
 * after this segment is coded can pass the count to the segment start and
 * rewrite the 24-bit cpb_removal_delay of the segment's first pic_timing
 * afterwards. With hrd_segmented 0 it must then also rewrite the initial
 * delays of every buffering period after the stream's first, the
 * segment's own (a full buffer under vbr) and its scene-cut ones alike:
 * C.3 bounds each by the previous access unit's final arrival, which only
 * the whole stream's schedule gives. */
        int hrd_bp_ticks;
        /* 1 = this encode is ONE OF SEVERAL segments concatenated into the
 * output. It suppresses the buffering period this encoder would otherwise
 * open at each of its own mid-stream IDRs, and the reason is arithmetic
 * rather than taste: hrd_bp_ticks above is measured from the previous
 * SEGMENT's first picture, so it is only the right answer when no other
 * buffering period was opened in between. The encoder places IDRs at scene
 * cuts that the caller splitting the work never sees, and one of those
 * inside the previous segment silently re-anchors the clock the next
 * segment is counting back to -- measured on a 300-frame clip whose last
 * cut landed at frame 139, which moved the removal time at the join by
 * 2.8 seconds and overflowed the buffer to 385% of its size.
 *
 * So in a segmented encode the buffering periods are exactly the segment
 * starts, one per GOP, and they are exact. The cost is that a mid-segment
 * IDR is still a random access point for a decoder but not one the HRD can
 * be initialised at. A single-segment encode, or a caller that rewrites
 * the join timing (see hrd_bp_ticks), leaves this 0 and gets a buffering
 * period at every IDR. */
        int hrd_segmented;
        int pass;           /* 2-pass: 1 = analysis (write stats), 2 = final (read) */
        const char *stats;  /* 2-pass stats file path: required for YAH264_RC_2PASS,
                             * on every pass; open refuses NULL */
        /* Pass-2 bit budget for THIS encoder instance, in bits. 0 = derive it
 * from bitrate x (frames in the stats file) / fps, which is right only
 * when the instance codes the whole stream. A GOP-parallel caller hands
 * each per-GOP encoder its own slice of the stats file, so it must also
 * hand it that slice's share of the global budget -- otherwise every GOP
 * gets the stream-average rate and 2-pass stops moving bits between
 * hard and easy GOPs, which is the whole point of the mode. */
        double tp_target_bits;
        int lookahead;      /* lookahead window in frames (mb-tree propagation depth) */
        /* Coded-QP bounds and the per-frame step limit the rate control works
 * inside. All three are zero-as-unset: 0 resolves to 0, 51 and 4, which
 * are the bounds and the step every mode already used. qp_min is the
 * one whose unset value and off value coincide. */
        int qp_min;         /* lowest coded QP the rate control may pick (0 = 0) */
        int qp_max;         /* highest (0 = 51) */
        int qp_step;        /* largest QP move between consecutive frames of one
 * type, in QP (0 = 4) */
        /* Initial VBV buffer occupancy. <= 1 is a fraction of vbv_bufsize,
 * above 1 is kbit. 0 = unset = start full, which is what a stream that
 * starts the output does. A segment that follows another in the output
 * spells its own occupancy with vbv_seg_join, not with this. */
        double vbv_init;
    } rc;

    int annexb;             /* 1 = emit Annex-B start codes (the only mode) */

    /* --- appended 2026-09-16 (A-plumb). Every one of these is a value the
     * encoder used to spell as a literal. Each default reproduces that
     * literal exactly, so a param struct filled by yah264_param_default and
     * left alone encodes what it always did.
     *
     * The three booleans are ON at their default and are written by
     * yah264_param_default, on the `sei` precedent: a caller that memsets and
     * skips param_default gets them off, which is why the struct's contract
     * has always been "zero-initialise, THEN yah264_param_default". */
    int deblock;            /* 1 = in-loop deblocking filter (the default) */
    int deblock_alpha;      /* slice_alpha_c0_offset_div2, -6..6 (0 = neutral),
                             * or YAH264_DEBLOCK_AUTO (the default) */
    int deblock_beta;       /* slice_beta_offset_div2, -6..6 (0 = neutral),
                             * or YAH264_DEBLOCK_AUTO (the default) */
    int b_pyramid;          /* 1 = hierarchical B when bframes >= 2 (the default),
 * 0 = a flat B run. There is no `strict` here yet. */
    int weightb;            /* 1 = implicit weighted biprediction on B slices
 * (the default), 0 = weighted_bipred_idc 0 */
    int constrained_intra;  /* 1 = PPS constrained_intra_pred_flag: intra
 * prediction in a P or B slice reads neither the
 * samples nor the intra mode of an inter-coded
 * neighbour, so an intra macroblock survives the
 * loss of the inter data around it. 0 = the
 * default, where every decoded neighbour is a
 * reference. Costs bits; buys error resilience. */
    int chroma_qp_index_offset;  /* PPS chroma_qp_index_offset, -12..12. Reaches
 * the quantiser AND the deblock chroma edge QP,
 * as the spec requires. YAH264_CQP_AUTO (the
 * default) picks it from the picture size. */
    int mvrange;            /* vertical motion-vector range in LUMA SAMPLES.
 * 0 = the level's own Table A-1 bound, which is
 * what the encoder always used. A value tighter
 * than the level's narrows the search; a wider one
 * is refused, because the level is a conformance
 * bound and not a suggestion. */
    int sps_id;             /* seq_parameter_set_id written in the SPS and named
 * by the PPS. 0..31; default 0. */
    int slices;             /* coded slices per picture, cut on macroblock-row
 * boundaries. 0 and 1 both mean one slice, which
 * is the default and what every picture was before.
 * Each slice is independently decodable -- no
 * prediction, no entropy state and no mb_qp_delta
 * chain crosses its first row -- so a decoder can
 * resynchronise at any of them, and each becomes
 * its own NAL unit. The in-loop filter is NOT cut:
 * every slice header says
 * disable_deblocking_filter_idc 0, so the picture
 * is deblocked whole and slice edges do not show.
 * More slices cost bits. Clamped to the picture's
 * macroblock row count. Slices are not a threading
 * vehicle here (the wavefront is), so this buys
 * loss resilience and decoder parallelism, not
 * encoder speed. */
    /* Forced profile_idc: 66 Baseline, 77 Main, 100 High, 110 High 10,
 * 122 High 4:2:2, 244 High 4:4:4. 0 = derive it from the tools and the
 * content, which is what the encoder has always done.
 *
 * It is a CONSTRAINT, not a label. encoder_open refuses a profile the
 * content or the tool-set cannot fit -- High for 4:4:4 input, anything
 * below High 10 for a 10-bit build, Baseline with CABAC or B frames --
 * rather than writing a profile_idc the stream does not obey. Narrowing
 * the tools to fit is the CALLER's job, and the CLI does it for the
 * tools the preset chose while refusing the ones you asked for by name. */
    int profile_idc;

    /* --- stream-level signalling (A-plumb). None of it moves a sample; all of
     * it changes the bytes, so each one is off by default. --- */
    int aud;                /* 1 = an access unit delimiter (NAL type 9) opens
 * every access unit */
    int pic_struct;         /* 1 = the VUI sets pic_struct_present_flag and
 * every picture carries a pic_timing SEI. The
 * value written is 0, a progressive frame, until
 * field coding exists to write anything else. */
    int frame_packing;      /* frame_packing_arrangement_type (Table D-8):
 * 0 checkerboard, 1 column, 2 row, 3 side-by-side,
 * 4 top-bottom, 5 frame alternation, 6 2D,
 * 7 tile. -1 = off, and param_default writes that,
 * because 0 is a real arrangement. */
    int cll_max, cll_avg;   /* content light level, cd/m^2. Both 0 = no SEI. */
    int mastering_set;      /* 1 = the mastering values below are meaningful */
    unsigned mastering_prim[6];  /* G.x G.y B.x B.y R.x R.y, 0.00002 units --
 * the SPEC's order, not the R,G,B a person
 * writes; the caller reorders */
    unsigned mastering_wp[2];    /* white point x, y, same units */
    unsigned mastering_max;      /* max display luminance, 0.0001 cd/m^2 */
    unsigned mastering_min;      /* min display luminance, same units */
    int alternative_transfer;    /* H.273 transfer code a display should prefer
 * over the VUI's. 0 or 2 = no SEI (0 is
 * "reserved" in H.273, so it is free to mean
 * off, and 2 says nothing a display can use). */
    int overscan;           /* 0 = not signalled, 1 = overscan_appropriate 0
 * (show the whole picture), 2 = 1 (crop is fine) */
    int video_format;       /* VUI video_format, 0..5. -1 and 0 differ: 0 is
 * "component" and 5 is "unspecified", so
 * param_default writes -1 for "leave it at 5". */
    int stitchable;         /* 1 = size the DPB from the LEVEL rather than from
 * this encode's ref/bframes, so two streams made
 * with different settings at the same geometry
 * carry the same SPS and concatenate. Costs
 * nothing in bits beyond the SPS itself; a bigger
 * declared DPB does not make the encoder keep
 * more pictures. */
    /* PAFF field coding: 0 = frame pictures (the default), 1 = top field first,
 * 2 = bottom field first. Each input frame is coded as two field pictures
 * of half the height, in the named order. An I frame becomes a pair of I
 * fields; a P frame a pair of P fields, each referencing the SAME-PARITY
 * field of the frames before it. Refused together with B frames, with the
 * hardware backend, and with 4:2:2 / 4:4:4 input (PAFF-1). MBAFF is not
 * implemented and will not be: docs/what-we-dont-do.md. */
    int interlaced;
    int fake_interlaced;    /* 1 = declare the sequence as one that MAY contain
 * field pictures (frame_mbs_only_flag 0) while
 * coding nothing but frame pictures. Every sample
 * is coded exactly as it would be without it; the
 * SPS geometry and one bit per slice header
 * change. For a downstream tool that refuses a
 * progressive-only sequence. */

    /* --- HRD signalling (B-hrd). The buffer model the rate control already
     * obeys, written into the stream so a receiver can verify it instead of
     * taking it on trust. Off by default: it costs an SEI per picture. --- */
    int nal_hrd;            /* YAH264_NAL_HRD_*. Both rc.vbv_maxrate and
 * rc.vbv_bufsize are required; encoder_open
 * refuses the setting without them, because there
 * is no buffer to declare. VBR declares cbr_flag
 * 0 and changes headers only, so the pictures are
 * the same samples the same VBV encode already
 * produced. CBR declares cbr_flag 1, which says
 * the channel runs at the declared rate for the
 * whole stream, so the access units are padded up
 * to it (see `filler`). */
    int filler;             /* Pad each access unit with a filler NAL (type 12)
 * so the constant delivery schedule is true.
 * ZERO IS UNSET, not off: it follows nal_hrd, so
 * CBR pads and everything else does not. Off is
 * YAH264_FILLER_OFF, by the same convention
 * scenecut and sync_lookahead use and for the
 * same reason -- a caller who memset the struct
 * and set nal_hrd by hand would otherwise get CBR
 * headers over an unpadded stream, which is a
 * non-conforming stream and no diagnostic. 1
 * forces it on, and is refused outside CBR:
 * under VBR the declared schedule already lets
 * the channel pause, so padding would buy nothing
 * and cost the bits. */

    /* --- rate-control bounds (B-rcbounds). Rate-control values, but appended
     * here rather than inside `rc` for the reason every other appended block
     * is: growing a nested struct moves every field after it. --- */
    /* Ceiling on the QP the VBV may raise a frame to in CRF mode. 0 = unset,
 * which is the ceiling the coded-QP bound already gives (rc.qp_max, or 51).
 * Needs both rc.method _CRF and a VBV; encoder_open refuses it otherwise,
 * because with no VBV nothing raises the QP for it to bound.
 *
 * It bounds the RAISE, never the mapping: a frame the rate factor already
 * puts above this keeps the QP it was given. What it buys is a quality
 * floor, and what it costs is the buffer model -- a frame that would have
 * been starved down to fit is coded at this QP instead and the buffer is
 * allowed to under-run. That is the whole point of the option and it is not
 * a defect; scripts/vbv_check.py reports the under-run rather than hiding
 * it. Do not set it on a stream that has to be HRD-conformant. */
    double crf_max;
    /* How far single-pass ABR may drift from its target before the correction
 * term answers, as a fraction of the target bitrate. 0 = unset = 1.0, which
 * is the tolerance every ABR encode has used and is byte-identical to it.
 * Smaller tightens the loop: the correction reacts to a smaller error, so
 * the rate tracks closer and the quality swings more. HUGE_VAL (the CLI's
 * `--ratetol inf`) disables the correction entirely and leaves the rate to
 * the allocator alone. Y264_ABR_TOL still overrides it. */
    double ratetol;

    /* --- explicit P-slice weighted prediction (B-weightp). --- */
    /* How P slices use weighted prediction. ZERO IS UNSET, not off, by the
 * convention `scenecut` and `sync_lookahead` already use: a caller that
 * memset the struct and skipped yah264_param_default would otherwise get a
 * stream unlike every stream this encoder has written.
 *
 * YAH264_WEIGHTP_OFF clears weighted_pred_flag: no pred_weight_table in any
 * P slice header, and the weight is out of the prediction and the motion
 * search alike. It is the one value that can lower the declared profile,
 * because Baseline forbids the tool and nothing else here asserted it.
 *
 * 1 is the default, and what every encode before this flag did: one luma
 * weight and offset per list-0 reference, estimated from the frame's DC
 * ratio against that reference, which is what a fade looks like from
 * outside.
 *
 * 2 refines that estimate against the pixels and, on a frame where it
 * fires, codes the chosen reference TWICE -- once plain, once carrying the
 * weight -- so the mode decision picks weighted or plain per macroblock
 * instead of per frame. The duplicate needs a list-0 slot to sit in, so it
 * is refused at `ref` 1, and it is refused with field coding. */
    int weightp;

    /* Periodic intra refresh (--intra-refresh). 1 = no keyframe after the
 * first IDR: a column of intra macroblocks sweeps the picture left to right
 * once every `keyint` frames instead, and the frame that starts each sweep
 * carries a recovery_point SEI promising an exact decode from there once
 * the sweep ends. Motion in the refreshed area never reads the area not yet
 * refreshed, so a decoder that joins at a recovery point converges, and no
 * frame is a keyframe-sized spike. Adaptive scene cuts are off: a cut
 * neither forces an IDR nor restarts the sweep. Refused with B frames, open
 * GOP, field coding and `stitchable`. 0 = off, the default. */
    int intra_refresh;

    /* Custom quant matrices, read only when cqm == YAH264_CQM_CUSTOM. Each list
 * is in RASTER order (row by row, as the --cqm4* options and a JM-format
 * --cqmfile spell it), every weight 1..255, and 16 everywhere is flat. The
 * 4x4 lists follow the SPS's order: Intra Y, Cb, Cr, then Inter Y, Cb, Cr.
 * The 8x8 lists are Intra Y and Inter Y; 4:4:4 never selects the 8x8
 * transform here, so its chroma 8x8 lists have no seat. A set that is flat
 * in every list writes no scaling matrix at all, the same stream as
 * YAH264_CQM_FLAT. */
    uint8_t cqm_4x4[6][16];
    uint8_t cqm_8x8[2][64];

    /* 1 = every partition of a P macroblock searches the one list-0 reference
 * its 16x16 search chose, instead of each 16x8, 8x16 and 8x8 partition
 * picking its own (--no-mixed-refs). B macroblocks already take the
 * 16x16's list-0 reference for their rectangles and quadrants. 0 = mixed
 * references, the default. */
    int no_mixed_refs;

    /* Leans the adaptive B placement toward more B frames (positive) or fewer
 * (negative), -100..100 (--b-bias). The placement keeps a frame as a B
 * while its best bidirectional cost stays under a fixed share of its intra
 * cost; the bias moves that share, linearly, toward the whole intra cost at
 * 100 (a frame turns into an anchor only where nothing predicts it better
 * than intra) and toward none at -100 (every frame is an anchor). The B-run
 * limit, the key-frame interval and scene cuts are untouched. Read only
 * with adaptive placement (badapt non-zero). 0 = the measured default. */
    int b_bias;

    /* Added to every idr_pic_id this encode writes (low 16 bits). Two IDR
 * pictures in consecutive access units must carry different ids (7.4.3),
 * and an encode numbers its own from 0, so a caller that concatenates
 * segments gives a segment that follows an IDR a base whose first id
 * differs from the id the previous segment ended on. 0 = the default. */
    int idr_pic_id_base;

    /* The fields among YAH264_SET_* that the caller chose on purpose. At
 * subme 1 to 7 under rate control, a few defaults follow the picture size
 * (yah264_param_size_defaults below). A field whose bit is set keeps the
 * value given. 0 = none, so every size default applies. Start from
 * yah264_param_default(), or zero the struct, so the mask reads 0. */
    unsigned explicit_set;

    /* The pool width the staircase's vertical motion clamp is sized for. The
 * clamp is the one input to the bits that follows the pool width, so a wider
 * pool can run with the clamp of a narrower one: N > 0 sizes it as if the
 * pool were min(N, its real width) wide, while the pool keeps every thread.
 * Pictures that move far up or down can get a wider clamp than this sets.
 * 1 acts as 2, the narrowest pool. 0 = the real width, the default, or 16
 * when threads and frame_threads are both 0 (see yah264_threads_auto). */
    int lag_threads;

    /* 1 = no mb-tree propagation. 0 = the default, mb-tree on except at
 * constant QP. superfast and ultrafast set it, and a deeper rc.lookahead set
 * after either preset runs without mb-tree until this is cleared. */
    int no_mbtree;
} yah264_param_t;

#define YAH264_SET_REF           (1u << 0)
#define YAH264_SET_B_PREME_SKIP  (1u << 1)
#define YAH264_SET_LR_SETTLE     (1u << 2)

/* param.weightp: 0 is unset (= 1), so off needs a value of its own. */
#define YAH264_WEIGHTP_OFF         (-1)

/* The partition mask the encoder will actually run, with AUTO resolved.
 *
 * AUTO is the set this encoder searched before `partitions` existed, spelled
 * out: every preset splits P macroblocks and B macroblocks and tries 4x4
 * intra; the sub-8x8 P shapes are an effort tier that arrives with the full-RD
 * analysis path at subme 8; and 8x8 intra needs the 8x8 transform to code it,
 * so a preset or a profile that turns the transform off drops the shape with
 * it. Deriving the default rather than tabulating it per preset is what keeps
 * `--subme 9` on a fast preset searching exactly what it searched before.
 *
 * Inline so the CLI can print the resolved set without a second copy of the
 * rule, and without a new exported symbol on both depth libraries. The
 * encoder resolves AUTO itself; call this only to show the set, and it
 * reflects the header you built against. */
static inline int yah264_partitions_resolved(const yah264_param_t *param)
{
    int subme;
    int mask;
    if (!param)
        return YAH264_PART_NONE;
    if (param->partitions != YAH264_PART_AUTO)
        return param->partitions;
    subme = param->subme > 0 ? param->subme : 10;
    mask = YAH264_PART_P8X8 | YAH264_PART_B8X8 | YAH264_PART_I4X4;
    if (subme >= 8)
        mask |= YAH264_PART_P4X4;
    if (param->transform8x8)
        mask |= YAH264_PART_I8X8;
    return mask;
}

/* Apply the defaults that follow the picture size, the way the software
 * encoder does at open. They apply at subme 1 to 7 under rate control. From a
 * longer side of 1920, AUTO partitions become 4x4 intra (plus 8x8 intra with
 * the 8x8 transform) and b_preme_skip 0 becomes 2. From 3840, lr_settle 0
 * becomes 2 and, at subme 7, ref 3 becomes 2. A field whose YAH264_SET_* bit is
 * set in explicit_set keeps its value, and partitions keeps any value but AUTO.
 *
 * Inline for the same reason as yah264_partitions_resolved: the CLI prints
 * the values the encode uses without a second copy of the rule. The encoder
 * applies this itself at open; call it only to show the resolved values, and
 * it reflects the header you built against. */
static inline void yah264_param_size_defaults(yah264_param_t *p)
{
    int longer;
    unsigned set;
    if (!p || p->subme < 1 || p->subme > 7 || p->rc.method == YAH264_RC_CQP)
        return;
    longer = p->width > p->height ? p->width : p->height;
    if (longer < 1920)
        return;
    set = p->explicit_set;
    if (p->partitions == YAH264_PART_AUTO)
        p->partitions = YAH264_PART_I4X4 | (p->transform8x8 ? YAH264_PART_I8X8 : 0);
    if (!(set & YAH264_SET_B_PREME_SKIP) && p->b_preme_skip == 0)
        p->b_preme_skip = 2;
    if (longer < 3840)
        return;
    if (!(set & YAH264_SET_REF) && p->subme == 7 && p->ref == 3)
        p->ref = 2;
    if (!(set & YAH264_SET_LR_SETTLE) && p->lr_settle == 0)
        p->lr_settle = 2;
}

/* param.nal_hrd: which hypothetical reference decoder model the SPS declares. */
#define YAH264_NAL_HRD_NONE 0
#define YAH264_NAL_HRD_VBR  1
#define YAH264_NAL_HRD_CBR  2
/* param.filler: 0 follows nal_hrd, 1 forces padding on, this forces it off. */
#define YAH264_FILLER_OFF          (-1)

typedef struct yah264_encoder yah264_encoder_t;

/* Library version string, e.g. "0.0.0". */
/* Everything this header declares is exported; everything else in the library
 * is not. The shared build compiles with hidden visibility so the dylib's own
 * internal calls stay direct rather than routing through the export table on
 * every kernel dispatch, which means the public entry points have to say so
 * explicitly or the shared object ships with nothing in it. */
#if defined(__GNUC__) || defined(__clang__)
#  define YAH264_EXPORT __attribute__((visibility("default")))
#else
/* MSVC would want dllexport when building and dllimport when consuming, which
 * needs a build-time define this project does not yet set. Windows is not a
 * tested target, so rather than ship a half-right guess, export nothing
 * special and leave it for whoever ports it. */
#  define YAH264_EXPORT
#endif

YAH264_EXPORT const char *yah264_version(void);

/* Bit depth this library was BUILT for, which a caller cannot infer from the
 * header alone: Y264_BIT_DEPTH defaults to 8 above when nothing defines it, and
 * the 8-bit and 10-bit builds install under the same soname, so a 10-bit dylib
 * loads happily under a header that has typed `pixel` as uint8_t and every
 * plane is then read at half its stride. pkg-config's Cflags carry the right
 * -DY264_BIT_DEPTH, so the compile-time path is covered; this is for the caller
 * that linked by hand or had the dylib swapped underneath it. Compare it
 * against Y264_BIT_DEPTH at open and refuse the mismatch. */
YAH264_EXPORT int yah264_bit_depth(void);

/* Space-separated list of CPU features the encoder auto-detected and will use
 * for kernel dispatch on this machine (e.g. "neon dotprod i8mm"), or "scalar".
 * The returned string is owned by the library. */
YAH264_EXPORT const char *yah264_cpu_features(void);

/* Fill param with defaults. Safe to call on a zeroed struct.
 *
 * It also writes `size`, and it is the only supported way to get that field
 * right. Every caller starts here, so a struct that reaches open without it
 * is a struct from some other build of this header. */
YAH264_EXPORT void yah264_param_default(yah264_param_t *param);

/* 2-pass: the weight one pass-1 stats record contributes to the pass-2 bit
 * allocation (the QP-invariant coding cost, complexity-compressed). Exposed so
 * a caller that splits a stats file along GOP boundaries can size each GOP's
 * share of the budget with the encoder's own formula instead of a copy of it. */
double yah264_2pass_stat_weight(double bits, int qp);

/* Apply a named speed preset ("ultrafast".."placebo"). Returns 0 on success,
 * -1 on an unknown name. */
YAH264_EXPORT int yah264_param_apply_preset(yah264_param_t *param, const char *preset);

/* The HDR10 option strings the command-line encoder takes, parsed into the
 * parameter struct so every caller validates them the same way:
 * "MaxCLL,MaxFALL" in cd/m^2 (cll_max, cll_avg) and
 * "G(x,y)B(x,y)R(x,y)WP(x,y)L(max,min)" in the SEI's own units, green, blue,
 * red in the spec's order (mastering_*). Digits only: no signs, no spaces.
 * Returns 0 with the fields set; 1 with the fields set and a warning in
 * err, for a value the SEI carries but a player may ignore; -1 with p
 * untouched and the reason in err. err may be NULL. */
YAH264_EXPORT int yah264_param_parse_cll(yah264_param_t *p, const char *s,
                                         char *err, size_t errlen);
YAH264_EXPORT int yah264_param_parse_mastering(yah264_param_t *p, const char *s,
                                               char *err, size_t errlen);

/* Open an encoder for the given parameters. Returns NULL on error.
 *
 * `param->size` must equal the library's own sizeof(yah264_param_t) or the
 * open is refused with a line on stderr naming both numbers. That is a caller
 * built against a different include/yah264.h, and the encode it would have
 * produced is not worth having. */
YAH264_EXPORT yah264_encoder_t *yah264_encoder_open(const yah264_param_t *param);

/* The hardware mode (docs/hardware-mode.md): the same handle and calls,
 * backed by Apple's fixed-function H.264 encoder through VideoToolbox. The
 * output is the hardware's stream, not this encoder's, so reconstruction and
 * the rate-control state calls return -1 on it. YAH264_HW_AUTO falls back to
 * the software encoder with one warning line on stderr when the hardware
 * refuses the session (no hardware, another process holding it, a format it
 * does not take); YAH264_HW_VIDEOTOOLBOX returns NULL instead. Passed at open
 * rather than carried in yah264_param_t so the parameter struct's layout is
 * unchanged. yah264_encoder_open is open_hw with YAH264_HW_OFF (the Y264_HW
 * environment knob, off | auto | videotoolbox, overrides it for the harnesses). */
#define YAH264_HW_OFF          0
#define YAH264_HW_AUTO         1
#define YAH264_HW_VIDEOTOOLBOX 2
YAH264_EXPORT yah264_encoder_t *yah264_encoder_open_hw(const yah264_param_t *param, int hw);
/* The name of the encoder behind a handle: "yah264" or the hardware's. */
YAH264_EXPORT const char *yah264_encoder_backend(const yah264_encoder_t *enc);

/* Video signal description for the VUI (colour primaries, transfer
 * characteristics, matrix coefficients: the H.273 codes, 2 = unspecified;
 * full_range 0/1; chroma_loc 0..5, -1 = not signalled). Set once after open
 * and before the headers or the first encode; the parameter struct is not
 * grown for it (ABI). Unset = nothing signalled, as before. Returns -1 for a
 * matrix the chroma format can't take: 0 (GBR) is valid only at 4:4:4. */
typedef struct {
    int full_range;
    int primaries, transfer, matrix;
    int chroma_loc;
} yah264_video_signal_t;
YAH264_EXPORT int yah264_encoder_set_video_signal(yah264_encoder_t *enc, const yah264_video_signal_t *vs);

/* Retrieve the NAL units that open the stream; write all of them, in order.
 * From the software encoder they are SPS and PPS, plus what the settings
 * call for ahead of the first slice: the access unit delimiter (aud), the
 * buffering period (nal_hrd), the settings record (sei) and frame packing
 * (frame_packing). On return *nal points at an array of *count NAL units
 * owned by the encoder. Returns 0 on success. The software encoder never
 * emits SPS or PPS from encode, so a stream starts with these NAL units.
 *
 * The display metadata (cll_*, mastering_*, alternative_transfer) is not
 * here. The software encoder's encode writes it in-band ahead of every IDR
 * and every recovery-point picture, the first IDR included, so a caller
 * that keeps only SPS and PPS as a decoder configuration record (MP4,
 * Matroska) loses none of it. Such a caller should still write this call's
 * SEI in-band ahead of the first slice.
 *
 * The hardware backend can't know the parameter sets before its first frame
 * is coded: there this may return no NAL units, and encode then puts SPS and
 * PPS ahead of the first slice it returns. It writes no display metadata
 * at all. */
YAH264_EXPORT int yah264_encoder_headers(yah264_encoder_t *enc,
                            yah264_nal_t **nal, int *count);

/* Encode one picture. On success returns the total number of bytes across the
 * emitted NAL units (>= 0) and sets *nal / *count to the encoder-owned output,
 * valid until the next call into the encoder.
 *
 * A call returns ZERO OR MORE NAL units, and a frame's NAL may be returned by a
 * LATER call than the one that submitted the picture : frames are
 * reordered/buffered, and with threading the final entropy emit of a burst can
 * stay in flight across the API boundary so the next call's analysis hides it.
 * NAL units are always returned in coding order. pic == NULL flushes: call it
 * repeatedly at end of stream until it returns 0 bytes with *count == 0.
 * Apart from the hardware backend's first output (see
 * yah264_encoder_headers), encode never emits SPS or PPS: write the headers'
 * NAL units first.
 *
 * Returns -1 on failure. A picture of the wrong size or chroma format is
 * refused and the encode can go on. After a forced type that can't be placed,
 * pictures are refused, and a flush returns the frames still held, then fails.
 * Some of those are lost with rc.lookahead under 2 or badapt 0. After any other
 * failure the software encoder's stream is incomplete and every later call fails
 * too: close it. */
YAH264_EXPORT int yah264_encoder_encode(yah264_encoder_t *enc,
                           yah264_nal_t **nal, int *count,
                           const yah264_picture_t *pic);

/* Point *pic at the encoder's reconstruction of the most recently encoded
 * picture (cropped to the coded width/height). The planes are owned by the
 * encoder and valid until the next encode call. Returns 0 on success, -1 if no
 * frame has been encoded yet. At subme 1 it also returns -1 for a picture no
 * other picture refers to: a B, or a P coded in a B's place before an IDR or at
 * the end. Its reconstruction is only finished for a recon callback
 * (yah264_encoder_set_recon_cb), registered before the first encode call. Used
 * to verify that the encoder's internal reconstruction matches an independent
 * decoder's output. */
YAH264_EXPORT int yah264_encoder_get_recon(yah264_encoder_t *enc, yah264_picture_t *pic);

/* Register a callback invoked once per emitted frame, in coding order, with the
 * frame's reconstruction (cropped) and its display index (input order). This is
 * the only way to capture every frame's recon when B-frames reorder coding vs
 * display order: a single encode call can emit an anchor plus several B's.
 * The picture planes are valid only for the duration of the callback. Pass
 * cb = NULL to clear. At subme 1, register it before the first encode call: a
 * picture already being coded without one may arrive undeblocked.
 *
 * `depth` is the sample width of rec->plane, 8 or 10: the picture carries
 * void* planes now, and a caller that registers ONE callback across both
 * libraries (the CLI's recon dumper does) would otherwise have to remember
 * which encoder each call came from. */
YAH264_EXPORT void yah264_encoder_set_recon_cb(yah264_encoder_t *enc,
                                  void (*cb)(void *ud, const yah264_picture_t *rec,
                                             int disp_index, int depth),
                                  void *ud);

/* The widest in-frame (frame_threads) row-wavefront a picture of this size can
 * use. The wavefront's cell (r,c) waits on (r-1,c+1), which fixes a critical
 * path of 2*(rows-1)+cols cell-times whatever the worker count, so past
 * work/critical-path workers a frame has no row left to hand out and the extra
 * threads buy only wake traffic. The encoder applies this to param.frame_threads
 * itself; it is public so a caller doing its own decomposition (as the CLI's
 * GOP splitter does) can spend the refused share somewhere it will be used
 * rather than handing out threads the encoder will decline.
 *
 * Depends on nothing but the picture size -- same answer on every machine, and
 * it never changes a bitstream. */
/* Take up to max display indices from the encoder's emitted-frame FIFO, in
 * CODING order, removing them. Returns how many were taken.
 *
 * A muxer needs this. B-frames are coded after the anchor that follows them in
 * display order, so one call can emit an anchor plus several B's and a caller
 * pairing packets with input timestamps in arrival order gets every B wrong:
 * the file plays with its presentation timestamps running backwards, which
 * looks like stutter rather than like an error. Drain it by the number of
 * packets you split, not once per encode call: a frame's finalisation and its
 * NAL are decoupled, so a call can finalise more frames than it appends NALs
 * for. Indices count input frames from zero, so a caller holding its own array
 * of timestamps indexes into it. */
YAH264_EXPORT int yah264_encoder_frame_order(yah264_encoder_t *enc, int *disp, int max);

/* Zones: per-frame-range overrides an orchestrator hands the encoder, the
 * engine side of a shot-based plan (docs/engine-interface.md). Frames are
 * indexed in input order from zero, [first, last] inclusive. YAH264_ZONE_IDR
 * forces an IDR at `first` (the lookahead treats it as a cut: an anchor, a new
 * GOP, keyint restarts); qp_offset is added to every frame's QP inside the
 * range, on top of whatever the rate control chose (CRF, CQP and ABR alike),
 * clamped to the QP range. With YAH264_ZONE_QP set, qp_offset is instead an
 * absolute base QP, 0..51, that replaces the rate control's for every frame
 * in the range; the frame-type cascade still sits on top of it, exactly as it
 * does on --qp, and the VBV does not move it. Zones may not overlap. The array
 * is copied; call before the frames it names are pushed (the safe order is
 * before the first encode). Returns 0, or -1 on bad arguments. */
typedef struct {
    int    first, last;
    int    flags;               /* YAH264_ZONE_* */
    double qp_offset;
} yah264_zone_t;
#define YAH264_ZONE_IDR 1
#define YAH264_ZONE_QP  2       /* qp_offset is an absolute base QP, not an offset */
YAH264_EXPORT int yah264_encoder_set_zones(yah264_encoder_t *enc, const yah264_zone_t *zones, int n);

/* Per-frame forces: the same plan, at its finest grain. A zone names a RANGE
 * and an offset; this names ONE frame and the decision itself. Frames are
 * indexed in input order from zero, one record per frame, and a frame no
 * record names is left entirely to the encoder.
 *
 * `type` replaces the lookahead's choice for that frame. `qp` replaces the
 * rate control's, and it is ABSOLUTE: 0..51 is the coded slice QP, not an
 * offset, and neither the frame-type cascade nor the VBV nor a zone's offset
 * moves it afterwards. -1 leaves the QP to the rate control, so a record can
 * force a type alone, a QP alone, or both.
 *
 * A force the encoder cannot honour is refused rather than approximated, and
 * the refusal names the frame: set_frame_forces rejects what it can see from
 * the array alone (a B at frame 0, a B with no B frames configured, an
 * out-of-range QP, a repeated frame index), and a B the lookahead cannot place
 * when it gets there -- the last frame of the stream, a frame the key-frame
 * interval has already claimed, one past the B-run limit -- fails the encode
 * call with the frame number on stderr.
 *
 * The array is copied and may be in any order. Call before the frames it names
 * are pushed. Returns 0, or -1 on bad arguments. */
typedef struct {
    int disp;               /* input frame index, from zero */
    int type;               /* YAH264_FORCE_* */
    int qp;                 /* absolute coded QP 0..51, or -1 for "rate control decides" */
} yah264_frame_force_t;
#define YAH264_FORCE_NONE 0     /* type is not forced (a QP-only record) */
#define YAH264_FORCE_IDR  1     /* an IDR: a new GOP, the key-frame interval restarts */
#define YAH264_FORCE_P    2     /* an anchor: a P frame (the first frame of a GOP is an IDR whatever this says) */
#define YAH264_FORCE_B    3     /* a leaf: a B frame. Whether it is itself a reference stays
 * the B-pyramid's choice, which is why there is no separate
 * non-reference seat here. */
YAH264_EXPORT int yah264_encoder_set_frame_forces(yah264_encoder_t *enc,
                                                  const yah264_frame_force_t *forces, int n);

/* Per-frame coding decisions, in CODING order, drained like frame_order: one
 * record per coded frame with its input index, slice type (0 I, 1 P, 2 B),
 * whether it is an IDR and a reference, and the slice QP the rate control
 * chose (per-macroblock offsets sit on top of it). Bytes are not here: the
 * caller has the NALs, and frame_order pairs them with these records. */
typedef struct {
    int disp;
    int type;
    int is_idr, is_ref;
    int qp;
} yah264_frame_stats_t;
YAH264_EXPORT int yah264_encoder_frame_stats(yah264_encoder_t *enc, yah264_frame_stats_t *out, int max);

YAH264_EXPORT int yah264_frame_thread_cap(int width, int height);

/* What param.threads = 0 resolves to on this machine: the online cores, at most 24.
 * On Linux the calling thread's affinity mask and the cgroup CPU quota cap it too.
 * An instance left at threads = 0 and frame_threads = 0 writes the bytes of a
 * 16-thread budget when auto resolves above 16, through lag_threads. Any
 * caller that passes this value as threads, or splits it over several
 * instances, sets lag_threads itself to keep that.
 * Exported so a caller splitting work across several encoder instances sizes its
 * budget from the same number the library would have used, instead of asking the
 * OS separately and drifting. Clamp per instance with yah264_frame_thread_cap:
 * this is how much machine exists, not how much one picture can use. */
YAH264_EXPORT int yah264_threads_auto(void);

/* Frames of input latency these parameters add through the decoupled
 * lookahead's lead -- i.e. param.sync_lookahead resolved (auto, explicit, or
 * off) and clamped the way encoder_open clamps it. encode returns no NAL for
 * that many calls beyond the B-frame reorder delay, which this does not include
 * and does not change. The lead never changes a bit, so this number is the
 * whole cost of it and a latency-sensitive caller should be shown it. It is
 * fixed for a given parameter struct on a given machine, not a count of
 * frames still buffered: to drain the encoder, flush with encode(pic == NULL)
 * until it returns 0 bytes with *count == 0. */
YAH264_EXPORT int yah264_lookahead_delay(const yah264_param_t *param);

/* Scene-cut pre-scan, for callers that split an input into independent GOP
 * encodes and want their boundaries to land on the real cuts instead of on
 * ceil(frames/keyint) arithmetic.
 *
 * Given the whole input's luma planes in display order, writes into idr[0..n) a
 * 1 for every frame this encoder's own lookahead would code as an IDR -- a
 * scene cut, or keyint frames since the last one -- and returns how many. A
 * scroll the search loses two or more frames in a row can place them elsewhere.
 * Returns -1 on bad arguments or allocation failure.
 *
 * Analysis only: it opens no encoder and emits no bits. The answer depends on
 * the input and the settings yah264_shotscan_signature names, so it is the
 * same at any `nthreads`; nthreads only says how much of the machine to scan
 * with. */
/* A shot, from the pre-scan: frames [first, last] between two scene cuts,
 * with the lowres intra cost (mean, peak) and the zero-motion inter cost
 * (mean, from the second frame) over it, and their ratio (low = static,
 * high = motion). Costs are in the lookahead's own lowres SATD units; compare
 * them across shots of one input, not across inputs. */
typedef struct {
    int    first, last;
    double icost_mean, icost_peak;
    double pcost_mean;
    double ratio;
} yah264_shot_t;
/* Pre-scan the input and return its shot table (plus the IDR map in `idr`
 * when non-NULL, as yah264_scan_idr_frames). A keyint IDR does not split a
 * shot. Returns the number of shots written, capped at max_shots, or -1. */
/* `depth` is the sample width of the planes in `luma`, 8 or 10, and it must
 * equal this library's own: the planes are void* and a mismatch would be read
 * silently at half or twice its stride, which is a scan that returns a plausible
 * IDR map for the wrong pixels. Mismatch returns -1 and scans nothing. */
YAH264_EXPORT int yah264_scan_shots(const yah264_param_t *param,
                                 const void *const *luma, const int *stride,
                                 int n, int nthreads, int depth,
                                 unsigned char *idr,
                                 yah264_shot_t *shots, int max_shots);

YAH264_EXPORT int yah264_scan_idr_frames(const yah264_param_t *param,
                            const void *const *luma, const int *stride,
                            int n, int nthreads, int depth,
                            unsigned char *idr);

/* The same IDR map, streamed: push each frame's luma (depth as above) in
 * display order and get frame n-1's decision back -- 1 = IDR (a cut, or keyint
 * frames since the last), 0 = not, -1 = nothing yet (the first push), -2 =
 * bad arguments. A decision needs its frame's successor, so it lands one push
 * late; flush returns the last frame's (-1 when nothing was pushed). Frame for
 * frame the map yah264_scan_idr_frames returns over the same frames. It holds
 * eight lowres frames, not the clip; one scan per input, not thread-safe. */
typedef struct yah264_cutscan yah264_cutscan_t;
YAH264_EXPORT yah264_cutscan_t *yah264_cutscan_open(const yah264_param_t *param, int depth);
YAH264_EXPORT int yah264_cutscan_push(yah264_cutscan_t *s, const void *luma, int stride);
YAH264_EXPORT int yah264_cutscan_flush(yah264_cutscan_t *s);
YAH264_EXPORT void yah264_cutscan_close(yah264_cutscan_t *s);
/* The last pushed frame's lowres plane and per-8x8-block lowres intra costs,
 * owned by the scan and valid for its next seven pushes; hand them to that
 * frame's encoder with yah264_encoder_lowres_hint before encoding it. */
YAH264_EXPORT int yah264_cutscan_lowres(const yah264_cutscan_t *s, const void **lowres,
                                        const int32_t **intra);
/* The whole-input pre-scan, streamed: the IDR map and the shot table that
 * yah264_scan_idr_frames and yah264_scan_shots return, built from frames
 * pushed in display order and then dropped, so a title costs one byte per
 * frame instead of its pixels. The answer is the whole-input scan's, field for
 * field and bit for bit; nthreads only says how much of the machine to scan
 * with. A push takes 1..max_batch frames (luma planes at `depth`, as above, at
 * param->width x height) and returns 0, or -1 on bad arguments or allocation
 * failure; a batch is scanned in parallel when nthreads > 1. finish settles
 * the last frame and returns the frame count; after it, idr copies the map
 * (n must be that count) and returns the IDR count, and shots copies up to
 * max_shots entries and returns how many there are in all (NULL/0 to ask).
 * One scan per input, not thread-safe. */
typedef struct yah264_shotscan yah264_shotscan_t;
YAH264_EXPORT yah264_shotscan_t *yah264_shotscan_open(const yah264_param_t *param, int depth,
                                                      int nthreads, int max_batch);
YAH264_EXPORT int yah264_shotscan_push(yah264_shotscan_t *s, const void *const *luma,
                                       const int *stride, int k);
YAH264_EXPORT int yah264_shotscan_finish(yah264_shotscan_t *s);
YAH264_EXPORT int yah264_shotscan_idr(const yah264_shotscan_t *s, unsigned char *idr, int n);
YAH264_EXPORT int yah264_shotscan_shots(const yah264_shotscan_t *s, yah264_shot_t *shots,
                                        int max_shots);
YAH264_EXPORT void yah264_shotscan_close(yah264_shotscan_t *s);
/* One line naming every setting the scan's answer depends on besides the
 * pixels (size, keyint and minimum, the cut threshold, whether the flash
 * guard runs, and the lowres cost knobs), resolved as the scan resolves them.
 * Two scans with the same signature over the same frames agree, so a caller
 * that saves a scan stores this beside it and refuses a reuse it does not
 * match. Returns the length written, or -1 if `cap` is too small. */
YAH264_EXPORT int yah264_shotscan_signature(const yah264_param_t *param, char *buf, int cap);

/* Lowres analysis the caller already has for the NEXT picture this instance
 * encodes (from yah264_cutscan_lowres, over the same input). Copied during
 * that yah264_encoder_encode call and used only where it is exactly what the
 * lookahead would compute, so the output never depends on it. */
YAH264_EXPORT int yah264_encoder_lowres_hint(yah264_encoder_t *enc, const void *lowres,
                                             const int32_t *intra);

/* Close the encoder and free all resources. */
YAH264_EXPORT void yah264_encoder_close(yah264_encoder_t *enc);

/* The ABR rate-controller state of an instance, for rc.carry. Fields are the
 * encoder's own; treat as opaque and pass through unchanged.
 *
 * The struct is versioned by `size`: set it to sizeof(yah264_rc_state_t)
 * before yah264_encoder_rc_state, and pass the export to
 * yah264_encoder_rc_import as it came back (it keeps the size). The library
 * writes and reads no byte past `size`, so a caller built against an older,
 * shorter struct keeps working when fields are appended; fields beyond the
 * caller's size are left at their defaults on import. A size below
 * YAH264_RC_STATE_MIN_SIZE is rejected. Append new fields at the end only. */
typedef struct yah264_rc_state {
    int      size;                             /* sizeof the caller's struct */
    int      valid;
    double   target_bpf;
    double   cum_target, cum_actual;           /* the overflow ledger */
    double   qp, scale[3], calqp[3];           /* the default model */
    int      inited[3], cal[3];
    double   rf_work_sum, rf_owed_bits;    /* the rate-factor models */
    double   ptrack_qp, ptrack_norm, last_ref_qp[2], type_last_qscale[3];
    double   st_cplx_total, st_cplx_weight;
    int      last_anchor_type;
    double   rf2_kc[3];                        /* the in-flight predictor's per-type */
    int      rf2_kc_cal[3];                    /* calibration (appended 2026-09-04) */
    double   vbv_fill;                         /* VBV occupancy at the export, bits */
    int      vbv_have;                         /* vbv_fill is meaningful (appended 2026-10-03) */
    double   rf_rec_work, rf_rec_owed;         /* the rate factor over about the last second */
    double   rf_rec_lost;                      /* history that rate factor set aside */
    double   rf_rec_qcut;                      /* the ledger QP it was first cut from */
    int      rf_rec_state;                     /* 0 not cut yet, 1 cut, 2 restored and off */
} yah264_rc_state_t;

/* The smallest size accepted: the struct up to and including last_anchor_type. */
#define YAH264_RC_STATE_MIN_SIZE \
    (offsetof(yah264_rc_state_t, last_anchor_type) + sizeof(int))

/* Export the ABR state after the flush (all frames accounted). out->size must
 * be set (see above). Returns 0 and out->valid = 1 for an ABR instance, for
 * CRF under a VBV, whose export carries the buffer occupancy, and for a pass 2
 * or 3 under a VBV, whose export adds its spend against its budget; -1
 * otherwise, with out->valid = 0 when out->size is accepted and nothing
 * written when it is not. */
YAH264_EXPORT int yah264_encoder_rc_state(const yah264_encoder_t *enc, yah264_rc_state_t *out);

/* --- ABR state carried across GOP-parallel encoder instances ---------------
 * A caller that opens one encoder per GOP would otherwise restart the rate
 * controller at every keyint and re-pay its startup transient (the first I
 * at the seed QP, the ramp after it) once per GOP, which a single-instance
 * encoder such as the reference encoder never does. Call right after yah264_encoder_open and
 * before the first frame: `state` is an export from an earlier instance;
 * `frames_ahead` is how many frames of OTHER instances lie between that
 * export and this instance's first frame (GOPs still in flight), which the
 * import credits at the target rate. A pass 2 or 3 under a VBV imports the
 * occupancy (below) and the exporter's spend past its budget, which comes
 * off this instance's. CRF under a VBV imports the buffer and what its
 * plan has measured (below).
 * Returns 0, or -1 if the instance is none of these, has already coded a
 * frame, or the state is not valid or its size is not accepted (nothing
 * changes). Functions only, so the parameter struct's layout is unchanged. */
YAH264_EXPORT int yah264_encoder_rc_import(yah264_encoder_t *enc, const yah264_rc_state_t *state,
                                        int frames_ahead);
/* With frames_ahead == 0 the import also continues the exporter's VBV buffer
 * at its exact occupancy: the exporter is the segment immediately before this
 * one in the output, so its final occupancy IS this segment's starting one.
 * With frames ahead it is not, and the instance keeps the handoff assumption
 * of rc.vbv_seg_join. A CRF instance under a VBV takes nothing but the buffer
 * and what its plan has measured, so it imports only with frames_ahead == 0. */

/* --- VBV handoff at the END of a segment ------------------------------------
 * rc.vbv_seg_join lets a segment assume it starts at the handoff occupancy
 * rather than full: just under three quarters of the buffer under CRF, half
 * under a bitrate, or for a two-pass pass 2 the level its GOP split planned.
 * That assumption is only sound if the
 * segment before it really did exit at or above that level, which is what this
 * asks of an instance: it will code `nframes` frames and the segment after it
 * starts from the handoff assumption, so steer the buffer to end at or above
 * the handoff level. Concatenation is then safe by induction: a buffer that
 * starts at least as full as the model assumed stays at least as full as the
 * model through every frame, because the buffer law is monotone in the
 * occupancy. Call after yah264_encoder_open and before the first frame.
 * Returns 0, or -1 when the instance has no VBV or has started (nothing
 * changes). A caller whose next segment imports the exact occupancy
 * (yah264_encoder_rc_import with no frames ahead) has no need to call it. */
YAH264_EXPORT int yah264_encoder_vbv_handoff(yah264_encoder_t *enc, int nframes);

/* --- one rate factor for concurrent per-GOP instances -----------------------
 * A caller that codes several GOPs of one ABR encode AT THE SAME TIME cannot
 * chain them through rc_import: the predecessor is still coding. Each instance
 * would then solve its own GOP's rate problem, so an easy GOP spends the same
 * bits as a hard one -- a per-GOP constant bitrate where a single instance
 * spends at a constant quality. A shared ledger gives them one rate factor:
 * every instance adds its coded frames to it and decides against the totals,
 * so the complexity of every GOP coded so far sets the operating point of
 * each. Bits then depend on how the instances interleave in time, so output
 * is not repeatable across runs; a caller that needs that leaves it off.
 * yah264_encoder_rc_share must be called after open and before the first
 * frame, on ABR instances only (-1 otherwise); the ledger must outlive every
 * instance attached to it. */
typedef struct yah264_rc_shared yah264_rc_shared_t;
YAH264_EXPORT yah264_rc_shared_t *yah264_rc_shared_new(void);
YAH264_EXPORT void yah264_rc_shared_free(yah264_rc_shared_t *s);
YAH264_EXPORT int yah264_encoder_rc_share(yah264_encoder_t *enc, yah264_rc_shared_t *s);

/* ===========================================================================
 * Live control (docs/live-control.md).
 *
 * Between encode calls a caller hands the encoder control events. Each names
 * the input frame it lands on (pictures handed to encode, counted from zero,
 * the index zones and frame stats use) or YAH264_CTL_NEXT for the next one.
 * An event may name a frame only while that frame has not been handed in;
 * after that it is refused with YAH264_CTL_ELATE, however deep the pipeline.
 *
 *   RATE, CRF   take effect at the rate-control decision of the first frame,
 *               in coding order, numbered F or later: every frame from F on is
 *               coded under them, and so is a reordered B frame below F that
 *               is coded after that decision.
 *   QP_LIMITS   every frame numbered F or later, exactly.
 *   KEYFRAME    frame F is an IDR that starts a closed GOP.
 *   ZONE        every frame F..last, exactly; qp_offset is added to each
 *               frame's QP (rounded to a whole QP), as a plan zone's is.
 *
 * With no events the stream is byte-identical to an encode that never called
 * these. A recorded log of events replays to the same bytes at --threads 1.
 *
 * Both structs are versioned by `size`, their first field: fields are only
 * appended, the library reads none past the caller's size and treats them as
 * unset, and a size below the first version's or above the library's is
 * refused. None of this touches yah264_param_t.
 *
 * Bounds: at most 4096 queued events may name frames after the next one to be
 * handed in, and queued events plus applied records not yet drained may number
 * at most 1 << 20 (events for the next frame count only toward this one); past
 * either an event is refused with YAH264_CTL_EFULL, so a queued event always
 * has a record slot. An event is 120 bytes, so the live queue and records
 * together are at most about 126 MB at the bound. Their buffers grow by
 * doubling and shrink only once under a quarter full, so what is allocated
 * can reach about 2.25 times that (about 285 MB) and stays there while
 * records go undrained; a doubling realloc briefly adds the old block on top,
 * and yah264_encoder_control_check() holds a copy of the queue while it runs.
 * A RATE event's submit replays the queued rate events, and a QP_LIMITS
 * submit the queued frame events, each O(queued), under the lock the
 * encoder's rate decisions also take. */
typedef struct {
    int     size;               /* sizeof(yah264_control_t); yah264_control_init sets it */
    int     kind;               /* YAH264_CTL_* */
    int64_t frame;              /* landing input frame, or YAH264_CTL_NEXT; resolved on return */
    int64_t applied_frame;      /* out (controls_applied): where it took effect, -1 if never */
    int     bitrate_kbps;       /* RATE: 0 = unchanged */
    int     vbv_maxrate_kbps;   /* RATE: 0 = unchanged */
    int     vbv_bufsize_kbit;   /* RATE: 0 = unchanged */
    double  crf;                /* CRF: 0 < crf <= 51 */
    int     qp_min, qp_max;     /* QP_LIMITS: -1 = unchanged */
    int64_t last;               /* ZONE: last frame, inclusive */
    double  qp_offset;          /* ZONE */
    int     fps_num, fps_den;   /* FPS (not supported) */
    char    preset[32];         /* PRESET (not supported) */
    int     width, height;      /* RESOLUTION (not supported) */
} yah264_control_t;

#define YAH264_CTL_NEXT        (-1)

#define YAH264_CTL_RATE        1
#define YAH264_CTL_CRF         2
#define YAH264_CTL_QP_LIMITS   3
#define YAH264_CTL_KEYFRAME    4
#define YAH264_CTL_ZONE        5
#define YAH264_CTL_FPS         6    /* refused: YAH264_CTL_EUNSUPPORTED */
#define YAH264_CTL_PRESET      7    /* refused: YAH264_CTL_EUNSUPPORTED */
#define YAH264_CTL_RESOLUTION  8    /* refused: YAH264_CTL_EUNSUPPORTED */

#define YAH264_CTL_OK            0
#define YAH264_CTL_EINVAL       (-1) /* bad pointer, size or value */
#define YAH264_CTL_EUNSUPPORTED (-2) /* this library does not implement the kind */
#define YAH264_CTL_ELATE        (-3) /* the landing frame has already been handed in */
#define YAH264_CTL_EMODE        (-4) /* does not fit the encode's rate-control mode */
#define YAH264_CTL_EHRD         (-5) /* would break the signalled HRD (--nal-hrd) */
#define YAH264_CTL_ELEVEL       (-6) /* exceeds the declared level */
#define YAH264_CTL_ECONFLICT    (-7) /* overlaps a zone already set */
#define YAH264_CTL_ENOMEM       (-8)
#define YAH264_CTL_EFULL        (-9) /* the control queue is full: resend once events have landed */

/* Zero the event, set its size and kind, land it on the next frame and leave
 * every field unset. */
YAH264_EXPORT void yah264_control_init(yah264_control_t *ev, int kind);
YAH264_EXPORT const char *yah264_control_strerror(int err);

/* Validate and queue one event. Returns YAH264_CTL_OK with ev->frame resolved,
 * or a negative YAH264_CTL_* code and nothing queued. Call between encode
 * calls, from the thread that calls encode. */
YAH264_EXPORT int yah264_encoder_control(yah264_encoder_t *enc, yah264_control_t *ev);

/* Check n events as yah264_encoder_control would take them, in order, each
 * as if the ones before it and everything already queued were queued too,
 * against the encoder's current state. Nothing is queued or changed, and
 * there is no queue bound. Returns YAH264_CTL_OK with *bad_index set to -1,
 * or the first refusal's code with its index in *bad_index. A bad pointer or n < 0 returns
 * YAH264_CTL_EINVAL with *bad_index -1 (not written when bad_index is
 * NULL). Each event's size is checked as yah264_encoder_control checks it.
 * Call it between encode calls, from the thread that calls encode. */
YAH264_EXPORT int yah264_encoder_control_check(yah264_encoder_t *enc, const yah264_control_t *ev,
                                               int n, int *bad_index);

/* Drain the events that took effect since the last call, in the order they
 * were applied, each with applied_frame set. After the flush, an event whose
 * frame never arrived comes back with applied_frame -1. Returns the count, or
 * -1 on bad arguments or when records were lost since the last call (only an
 * allocation failure loses one). The caller's out[] entries must
 * have size set (the library writes no byte past it); yah264_control_init
 * does that. */
YAH264_EXPORT int yah264_encoder_controls_applied(yah264_encoder_t *enc, yah264_control_t *out,
                                                  int max);

/* Backpressure and the live rate state. Set size, then call between encode
 * calls. Everything but oldest_age_ms is a function of the input and the
 * events, so it reads the same on a replay. Returns 0, or -1 on bad
 * arguments. */
typedef struct {
    int     size;               /* sizeof(yah264_status_t) */
    int64_t frames_in;          /* pictures handed in */
    int64_t frames_out;         /* coded frames returned */
    int     queue_depth;        /* frames_in - frames_out */
    int64_t next_frame;         /* the earliest frame an event can name */
    double  queue_ms;           /* queue_depth at the open-time frame rate */
    double  oldest_age_ms;      /* wall time the oldest frame not yet returned has been inside */
    double  target_kbps;        /* current bitrate target, 0 if none */
    double  vbv_maxrate_kbps;   /* current buffer, 0 if none */
    double  vbv_bufsize_kbit;
    double  vbv_fill_bits;      /* buffer occupancy after the last frame whose bits the rate control has counted */
    double  budget_bits;        /* what the next frame may spend: the VBV fill, else the ledger surplus, else 0 */
    double  rate_balance_bits;  /* bitrate mode: target bits minus bits spent (positive = under) */
    int64_t controls_pending;   /* queued, not yet applied */
    int64_t controls_applied;   /* applied since open */
} yah264_status_t;
YAH264_EXPORT int yah264_encoder_status(yah264_encoder_t *enc, yah264_status_t *st);

#ifdef __cplusplus
}
#endif

#endif /* YAH264_H */
