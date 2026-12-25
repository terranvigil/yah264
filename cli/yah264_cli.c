/*
 * yah264_cli.c - command-line front end: Y4M in, Annex-B out
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "yah264.h"
#include "common/env.h"
#include "common/cpu.h"
#include "common/hugemem.h"
#include "hw/vt_map.h"
#include "ctl_log.h"
#include "memlimit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/resource.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif
/* ---------------------------------------------------------------------
 * Both libraries, one command line (item C3-10bit).
 *
 * The sample width is a compile-time type, so there are two encoder libraries
 * and there always will be; what there is no longer is two command lines.
 * yah264 links both archives and picks the encoder from the INPUT: a C420 y4m
 * goes to the 8-bit library, a C420p10 one to High 10, and --output-depth 10
 * puts 8-bit input through High 10 after an explicit upshift. The two are told
 * apart by name -- the 10-bit library's symbols carry a _10 suffix
 * (include/yah264.h's YAH264_API for the public entry points, a force-included
 * header for the internals) -- and by nothing else: same header, same structs,
 * same argument lists.
 *
 * This file is compiled at Y264_BIT_DEPTH 8, so the header hands it the 8-bit
 * names unsuffixed; the 10-bit ones it declares here. yah264_picture_t carries
 * its planes as void* for exactly this reason, so one struct and one dispatch
 * table serve both widths.
 * ------------------------------------------------------------------ */
const char *yah264_version_10(void);
int yah264_bit_depth_10(void);
const char *yah264_cpu_features_10(void);
void yah264_param_default_10(yah264_param_t *param);
int yah264_param_apply_preset_10(yah264_param_t *param, const char *preset);
yah264_encoder_t *yah264_encoder_open_10(const yah264_param_t *param);
yah264_encoder_t *yah264_encoder_open_hw_10(const yah264_param_t *param, int hw);
const char *yah264_encoder_backend_10(const yah264_encoder_t *enc);
int yah264_encoder_set_video_signal_10(yah264_encoder_t *enc, const yah264_video_signal_t *vs);
int yah264_encoder_headers_10(yah264_encoder_t *enc, yah264_nal_t **nal, int *count);
int yah264_encoder_encode_10(yah264_encoder_t *enc, yah264_nal_t **nal, int *count,
                             const yah264_picture_t *pic);
void yah264_encoder_set_recon_cb_10(yah264_encoder_t *enc,
                                    void (*cb)(void *, const yah264_picture_t *, int, int),
                                    void *ud);
int yah264_encoder_set_zones_10(yah264_encoder_t *enc, const yah264_zone_t *zones, int n);
int yah264_encoder_set_frame_forces_10(yah264_encoder_t *enc, const yah264_frame_force_t *forces, int n);
int yah264_encoder_frame_stats_10(yah264_encoder_t *enc, yah264_frame_stats_t *out, int max);
int yah264_encoder_frame_order_10(yah264_encoder_t *enc, int *disp, int max);
int yah264_frame_thread_cap_10(int width, int height);
int yah264_threads_auto_10(void);
int yah264_lookahead_delay_10(const yah264_param_t *param);
int yah264_scan_shots_10(const yah264_param_t *param, const void *const *luma,
                         const int *stride, int n, int nthreads, int depth,
                         unsigned char *idr, yah264_shot_t *shots, int max_shots);
int yah264_scan_idr_frames_10(const yah264_param_t *param, const void *const *luma,
                              const int *stride, int n, int nthreads, int depth,
                              unsigned char *idr);
yah264_shotscan_t *yah264_shotscan_open_10(const yah264_param_t *param, int depth,
                                           int nthreads, int max_batch);
int yah264_shotscan_push_10(yah264_shotscan_t *s, const void *const *luma, const int *stride, int k);
int yah264_shotscan_finish_10(yah264_shotscan_t *s);
int yah264_shotscan_idr_10(const yah264_shotscan_t *s, unsigned char *idr, int n);
int yah264_shotscan_shots_10(const yah264_shotscan_t *s, yah264_shot_t *shots, int max_shots);
void yah264_shotscan_close_10(yah264_shotscan_t *s);
int yah264_shotscan_signature_10(const yah264_param_t *param, char *buf, int cap);
void yah264_encoder_close_10(yah264_encoder_t *enc);
int yah264_encoder_rc_state_10(const yah264_encoder_t *enc, yah264_rc_state_t *out);
int yah264_encoder_rc_import_10(yah264_encoder_t *enc, const yah264_rc_state_t *state,
                                int frames_ahead);
int yah264_encoder_vbv_handoff_10(yah264_encoder_t *enc, int nframes);
yah264_rc_shared_t *yah264_rc_shared_new_10(void);
void yah264_rc_shared_free_10(yah264_rc_shared_t *s);
int yah264_encoder_rc_share_10(yah264_encoder_t *enc, yah264_rc_shared_t *s);
int yah264_encoder_control_10(yah264_encoder_t *enc, yah264_control_t *ev);
int yah264_encoder_controls_applied_10(yah264_encoder_t *enc, yah264_control_t *out, int max);
int yah264_encoder_status_10(yah264_encoder_t *enc, yah264_status_t *st);
int yah264_encoder_control_check_10(yah264_encoder_t *enc, const yah264_control_t *ev, int n, int *bad);

typedef struct yah264_api {
    int depth;                  /* the samples this table's library takes */
    const char *(*version)(void);
    const char *(*cpu_features)(void);
    void (*param_default)(yah264_param_t *);
    int  (*param_apply_preset)(yah264_param_t *, const char *);
    yah264_encoder_t *(*encoder_open)(const yah264_param_t *);
    yah264_encoder_t *(*encoder_open_hw)(const yah264_param_t *, int);
    const char *(*encoder_backend)(const yah264_encoder_t *);
    int  (*set_video_signal)(yah264_encoder_t *, const yah264_video_signal_t *);
    int  (*encoder_headers)(yah264_encoder_t *, yah264_nal_t **, int *);
    int  (*encoder_encode)(yah264_encoder_t *, yah264_nal_t **, int *,
                           const yah264_picture_t *);
    void (*set_recon_cb)(yah264_encoder_t *,
                         void (*)(void *, const yah264_picture_t *, int, int), void *);
    int  (*set_zones)(yah264_encoder_t *, const yah264_zone_t *, int);
    int  (*set_frame_forces)(yah264_encoder_t *, const yah264_frame_force_t *, int);
    int  (*frame_stats)(yah264_encoder_t *, yah264_frame_stats_t *, int);
    int  (*frame_order)(yah264_encoder_t *, int *, int);
    int  (*frame_thread_cap)(int, int);
    int  (*threads_auto)(void);
    int  (*lookahead_delay)(const yah264_param_t *);
    int  (*scan_shots)(const yah264_param_t *, const void *const *, const int *,
                       int, int, int, unsigned char *, yah264_shot_t *, int);
    int  (*scan_idr_frames)(const yah264_param_t *, const void *const *,
                            const int *, int, int, int, unsigned char *);
    yah264_shotscan_t *(*shotscan_open)(const yah264_param_t *, int, int, int);
    int  (*shotscan_push)(yah264_shotscan_t *, const void *const *, const int *, int);
    int  (*shotscan_finish)(yah264_shotscan_t *);
    int  (*shotscan_idr)(const yah264_shotscan_t *, unsigned char *, int);
    int  (*shotscan_shots)(const yah264_shotscan_t *, yah264_shot_t *, int);
    void (*shotscan_close)(yah264_shotscan_t *);
    int  (*shotscan_signature)(const yah264_param_t *, char *, int);
    void (*encoder_close)(yah264_encoder_t *);
    int  (*rc_state)(const yah264_encoder_t *, yah264_rc_state_t *);
    int  (*rc_import)(yah264_encoder_t *, const yah264_rc_state_t *, int);
    int  (*vbv_handoff)(yah264_encoder_t *, int);
    yah264_rc_shared_t *(*rc_shared_new)(void);
    void (*rc_shared_free)(yah264_rc_shared_t *);
    int  (*rc_share)(yah264_encoder_t *, yah264_rc_shared_t *);
    int  (*control)(yah264_encoder_t *, yah264_control_t *);
    int  (*controls_applied)(yah264_encoder_t *, yah264_control_t *, int);
    int  (*status)(yah264_encoder_t *, yah264_status_t *);
    int  (*control_check)(yah264_encoder_t *, const yah264_control_t *, int, int *);
} yah264_api;

static const yah264_api api8 = {
    8, yah264_version, yah264_cpu_features, yah264_param_default,
    yah264_param_apply_preset, yah264_encoder_open, yah264_encoder_open_hw,
    yah264_encoder_backend,
    yah264_encoder_set_video_signal, yah264_encoder_headers,
    yah264_encoder_encode, yah264_encoder_set_recon_cb,
    yah264_encoder_set_zones, yah264_encoder_set_frame_forces,
    yah264_encoder_frame_stats,
    yah264_encoder_frame_order,
    yah264_frame_thread_cap, yah264_threads_auto, yah264_lookahead_delay,
    yah264_scan_shots, yah264_scan_idr_frames,
    yah264_shotscan_open, yah264_shotscan_push, yah264_shotscan_finish,
    yah264_shotscan_idr, yah264_shotscan_shots, yah264_shotscan_close,
    yah264_shotscan_signature,
    yah264_encoder_close,
    yah264_encoder_rc_state, yah264_encoder_rc_import,
    yah264_encoder_vbv_handoff,
    yah264_rc_shared_new, yah264_rc_shared_free, yah264_encoder_rc_share,
    yah264_encoder_control, yah264_encoder_controls_applied, yah264_encoder_status,
    yah264_encoder_control_check,
};

static const yah264_api api10 = {
    10, yah264_version_10, yah264_cpu_features_10, yah264_param_default_10,
    yah264_param_apply_preset_10, yah264_encoder_open_10,
    yah264_encoder_open_hw_10,
    yah264_encoder_backend_10, yah264_encoder_set_video_signal_10,
    yah264_encoder_headers_10, yah264_encoder_encode_10,
    yah264_encoder_set_recon_cb_10, yah264_encoder_set_zones_10,
    yah264_encoder_set_frame_forces_10,
    yah264_encoder_frame_stats_10, yah264_encoder_frame_order_10,
    yah264_frame_thread_cap_10,
    yah264_threads_auto_10, yah264_lookahead_delay_10, yah264_scan_shots_10,
    yah264_scan_idr_frames_10,
    yah264_shotscan_open_10, yah264_shotscan_push_10, yah264_shotscan_finish_10,
    yah264_shotscan_idr_10, yah264_shotscan_shots_10, yah264_shotscan_close_10,
    yah264_shotscan_signature_10,
    yah264_encoder_close_10,
    yah264_encoder_rc_state_10, yah264_encoder_rc_import_10,
    yah264_encoder_vbv_handoff_10,
    yah264_rc_shared_new_10, yah264_rc_shared_free_10, yah264_encoder_rc_share_10,
    yah264_encoder_control_10, yah264_encoder_controls_applied_10, yah264_encoder_status_10,
    yah264_encoder_control_check_10,
};

/* The selected library, and the width of one sample in its pictures. 8-bit
 * until the Y4M header says otherwise, so everything that runs before the
 * header is parsed reads the encoder it always did. */
static const yah264_api *g_api = &api8;
static int g_enc_sample_sz = 1;

/* Bytes per luma/chroma sample ON DISK. 1 at 8-bit; 2 (16-bit little-endian,
 * as ffmpeg writes yuv420p10le / Y4M "C420p10") at 10/12-bit. The library's
 * `pixel` type is uint16 at BD>8 and the host is little-endian, so at a
 * matched depth the on-disk layout and the in-memory buffer are the same bytes
 * and the read path copies nothing. They differ only under --output-depth 10
 * on 8-bit input, which is the one case that has a conversion in it. */
static int g_in_sample_sz = 1;
static int g_upshift;           /* 8-bit input into the 10-bit library */
#define Y264_STR_(x) #x
#define Y264_STR(x) Y264_STR_(x)

/* Chroma subsampling of the input/recon, parsed from the Y4M C tag. Default
 * 4:2:0. Set once after the header is read; the single-threaded encode path and
 * the recon dumper read them. */
static int g_sub_w = 2, g_sub_h = 2;
/* 1 = the input is headerless planar YUV, so every frame is exactly one
 * payload with no FRAME line in front of it. Read by the three places that
 * walk the input: the streaming reader, the serial loop and the frame-count
 * estimator. */
static int g_raw_input;

/* Field order the input Y4M header declared: 0 = progressive or unstated,
 * 1 = It (top field first), 2 = Ib (bottom field first). */
static int g_y4m_interlace;

/* Y4M chroma tag matching g_sub_w/g_sub_h and the depth of the library that
 * produced the recon, which is the selected one and no longer the build's. */
static const char *y264_y4m_ctag(void)
{
    int d = g_api->depth;
    if (g_sub_w == 1 && g_sub_h == 1) return d > 8 ? "C444p10" : "C444";
    if (g_sub_w == 2 && g_sub_h == 1) return d > 8 ? "C422p10" : "C422";
    return d > 8 ? "C420p10" : "C420jpeg";
}

/* --seek's frame count, so a read error names the input file's frame */
static long g_seek_frames;

/* A 16-bit sample above the depth's maximum isn't 10-bit video (a 12- or
 * 16-bit file tagged p10, say), and the encoder's arithmetic assumes the
 * range, so the frame is refused like a truncated one. 0 when the plane is
 * in range, else its first offending value. */
static unsigned plane_bad_sample(const uint16_t *p, size_t n)
{
    const unsigned max = (1u << g_api->depth) - 1;
    unsigned hi = 0;
    for (size_t i = 0; i < n; i++) hi |= p[i];
    if (hi <= max) return 0;
    for (size_t i = 0; i < n; i++)
        if (p[i] > max) return p[i];
    return 0;
}

/* read_plane's answers */
#define RP_OK     1
#define RP_SHORT  0
#define RP_RANGE -1

/* The message for a failed read of input frame `frame` (counted from the
 * reader's start, which is after --seek). */
static void read_fail_report(int rp, unsigned bad, long frame)
{
    long f = frame + g_seek_frames;
    if (rp == RP_RANGE)
        fprintf(stderr, "y264: input sample %u on frame %ld is above %u, the %d-bit "
                "maximum: the input is not %d-bit video\n", bad, f,
                (1u << g_api->depth) - 1, g_api->depth, g_api->depth);
    else
        fprintf(stderr, "y264: short read on frame %ld\n", f);
}

/* Read one plane of `n` samples into a buffer of n * g_enc_sample_sz bytes.
 *
 * At a matched depth this is the fread it always was, into the whole buffer.
 * Under --output-depth 10 on 8-bit input the bytes are read into the SECOND
 * HALF of the destination and expanded in place, ascending: the write for
 * sample i lands on bytes 2i and 2i+1, the not-yet-read source bytes start at
 * n+i+1, and 2i+1 < n+i+1 for every i below n, so the expansion never passes
 * the read head. (Descending is the version that corrupts: it writes into the
 * tail before reading it.) */
static int read_plane(FILE *in, void *dst, size_t n, unsigned *bad)
{
    if (!g_upshift) {
        if (fread(dst, 1, n * (size_t)g_in_sample_sz, in) != n * (size_t)g_in_sample_sz)
            return RP_SHORT;
        if (g_in_sample_sz == 2 && (*bad = plane_bad_sample(dst, n)) != 0)
            return RP_RANGE;
        return RP_OK;
    }
    uint16_t *d16 = dst;
    uint8_t *tail = (uint8_t *)dst + n;         /* the 8-bit plane, right-aligned */
    if (fread(tail, 1, n, in) != n) return RP_SHORT;
    for (size_t i = 0; i < n; i++)
        d16[i] = (uint16_t)tail[i] << 2;        /* 8 -> 10 bits, MSB-aligned */
    return RP_OK;
}

/* the three planes of a frame, stopping at the first failure */
static int read_planes3(FILE *in, void *y, void *u, void *v, size_t ys, size_t cs,
                        unsigned *bad)
{
    int rp = read_plane(in, y, ys, bad);
    if (rp == RP_OK) rp = read_plane(in, u, cs, bad);
    if (rp == RP_OK) rp = read_plane(in, v, cs, bad);
    return rp;
}

/* The only caller of sysctlbyname() is y264_ram(), and that one is under
 * its own __APPLE__ guard. So the #endif belongs one line down, and while it
 * stretched to the end of this block the CLI did not compile on Linux AT ALL,
 * on any architecture -- 60-odd undeclared identifiers, the log level and the
 * VUI state among them. The ubuntu CI job is manual-only, so nothing had asked
 * the question since. */
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

static _Noreturn void die(const char *why);

/* allocations with nothing to fall back on */
static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) die("out of memory");
    return p;
}
static void *xmalloc(size_t n) { return xrealloc(NULL, n); }
static void *xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz);
    if (!p) die("out of memory");
    return p;
}

/* Video signal (VUI) from --range/--colorprim/--transfer/--colormatrix/
 * --chromaloc and the Y4M XCOLORRANGE tag. H.273 codes; names for the
 * common ones. Unset = nothing signalled. */
static yah264_video_signal_t g_vs = { 0, 2, 2, 2, -1 };
static int g_cut_split, g_shot_table, g_shot_crf;   /* --cut-split, --shot-table, --shot-crf (docs/shot-based.md) */
static const char *g_scan_in, *g_scan_out;         /* --scan-in / --scan-out FILE: the pre-scan's answer, reused or saved */
/* The engine hooks (docs/engine-interface.md, shot-based plan S4): a plan file
 * of zones, per-GOP frame-thread pinning, per-segment output and per-frame
 * stats. All opt-in; none changes the stream unless a zone says so. */
static yah264_zone_t *g_zones; static int g_nzones, g_plan_idr;
static yah264_frame_force_t *g_forces; static int g_nforces, g_force_idr;
/* A forced type or QP the encoder refused. Set from the GOP workers, read once
 * at the end: a refusal has to reach the exit status, or a run that coded the
 * wrong frames looks like a run that worked. */
static volatile int g_force_reject;
/* The first frame of the GOP instance that refused, so the frame number the
 * encoder printed (which counts from the instance's own first frame) can be
 * added back to a number in the file. -1 = the whole stream was one instance,
 * where the two already agree. */
static volatile int g_force_reject_base = -1;
/* Any other encode error inside a GOP worker, feed or flush: the GOP's
 * output stops there, so the run must not exit 0 with a short stream. */
static volatile int g_gop_encode_err;
static int g_gop_threads;                 /* --gop-threads K: every GOP instance's frame_threads */
static int g_threads_auto;                /* --threads was left to auto (0 / unset) */
static int g_lag_ref;                     /* the budget auto sizes the lag for; 0 = off */
/* Y264_GOP_TRACE=1: one stderr line per GOP (worker, frame-thread share, start
 * and end on the encode's own clock, the worker thread's CPU seconds, and the
 * process's CPU seconds and retired instructions over the GOP) plus the
 * reader's EOF, the dispatch, and the process totals at the end.
 * The occupancy question it answers -- are workers idle at the ends of the
 * encode, and how long does the dispatcher wait before the first GOP starts --
 * cannot be read off a CPU/wall ratio. Scheduling-only, output unchanged. */
static int g_gop_trace;
static struct timespec g_gop_trace_t0;
static double gop_trace_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - g_gop_trace_t0.tv_sec) +
           (double)(t.tv_nsec - g_gop_trace_t0.tv_nsec) * 1e-9;
}
/* Process CPU seconds and retired instructions so far, for the trace. Both
 * are process-wide, so a GOP's delta is its own cost only when one worker runs
 * (Y264_GOP_FORCE_G=1); with more workers the per-GOP column to read is the
 * worker thread's own CPU, which is the whole GOP's cost at one frame thread. */
static void gop_trace_proc(double *cpu, double *instr)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    *cpu = (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 +
           (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
    *instr = 0;
#if defined(__APPLE__)
    struct rusage_info_v4 ri;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0)
        *instr = (double)ri.ri_instructions;
#endif
}
static double gop_trace_tcpu(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static const char *g_segment_out;         /* --segment-out PATTERN (printf %d = GOP index) */
/* --open-gop. The GOP table is a table of IDRs: every boundary in it opens an
 * encoder instance of its own, with its own parameter sets, FrameNum and POC.
 * An open GOP's keyframe is none of those things, so with this set the keyint
 * cadence stops producing boundaries and the whole encode is one instance --
 * a cut (with --cut-split) or a plan IDR still splits, because both really are
 * IDRs. --threads then buys row wavefront inside that instance instead of
 * parallel GOPs, which is the price of the feature and not a bug to fix. */
static int g_open_gop;
static const char *g_frame_stats;         /* --frame-stats FILE (JSON lines) */
static int g_field_coded;                 /* --tff/--bff took: two coded pictures per frame */

/* --- verbosity ------------------------------------------------------------
 * One dial, four steps, and every informational line on stderr goes through
 * it. Errors and warnings are NOT informational: --quiet still prints them,
 * because a run that fails silently is worse than a noisy one. */
enum { LOG_ERROR = 1, LOG_WARN = 2, LOG_INFO = 3, LOG_DEBUG = 4 };
static int g_log = LOG_INFO;
static int g_no_progress;                 /* --no-progress */
#define LOGF(lvl, ...) do { if (g_log >= (lvl)) fprintf(stderr, __VA_ARGS__); } while (0)

/* --- the progress line ----------------------------------------------------
 * Only on a terminal. A gate's stderr is a file or a pipe, so nothing here
 * ever reaches a log, and --no-progress turns it off for a terminal session
 * that wants clean output. It is the only stderr in the CLI that rewrites its
 * own line, which is exactly why it must not run into a file. */
static int g_prog_on = -1;      /* -1 = not resolved yet */
static double g_prog_t0, g_prog_last;

static double prog_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void progress(long done, long total)
{
    if (g_prog_on < 0) {
        g_prog_on = !g_no_progress && g_log >= LOG_INFO && isatty(2);
        g_prog_t0 = g_prog_last = prog_now();
    }
    if (!g_prog_on) return;
    double t = prog_now();
    if (done > 0 && t - g_prog_last < 0.25) return;      /* four a second is plenty */
    g_prog_last = t;
    double el = t - g_prog_t0;
    double fps = el > 0 ? done / el : 0;
    if (total > 0)
        fprintf(stderr, "\ry264: %ld/%ld frames, %.1f fps   ", done, total, fps);
    else
        fprintf(stderr, "\ry264: %ld frames, %.1f fps   ", done, fps);
    fflush(stderr);
}

static void progress_done(void)
{
    if (g_prog_on > 0) { fputc('\r', stderr); fprintf(stderr, "%60s\r", ""); fflush(stderr); }
}

/* --- raw input and cropping ----------------------------------------------
 * g_in_w/g_in_h are the geometry of a frame ON THE INPUT, which is what the
 * reader's buffers and the file-length frame count are sized by. The encoder's
 * width/height are the CODED geometry, which --crop-rect makes smaller. The
 * two were the same number until 2026-09-16 and several places still read the
 * coded one where they mean the input one, so the distinction is worth
 * keeping loud. */
static int g_in_w, g_in_h;
static int g_crop_l, g_crop_t, g_crop_r, g_crop_b;

/* Plan file: one zone per line, "first last [idr] [qp+N|qp-N]", '#' comments.
 * Frames count from zero in input order, inclusive. */
static int parse_plan(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "y264: cannot read plan %s\n", path); return -1; }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#'); if (h) *h = 0;
        int first, last, nread = 0;
        if (sscanf(line, "%d %d%n", &first, &last, &nread) < 2) continue;
        g_zones = xrealloc(g_zones, (size_t)(g_nzones + 1) * sizeof *g_zones);
        yah264_zone_t *z = &g_zones[g_nzones++];
        z->first = first; z->last = last; z->flags = 0; z->qp_offset = 0;
        for (char *tok = strtok(line + nread, " \t\r\n"); tok; tok = strtok(NULL, " \t\r\n")) {
            if (!strcmp(tok, "idr")) { z->flags |= YAH264_ZONE_IDR; g_plan_idr = 1; }
            else if (!strncmp(tok, "qp", 2)) z->qp_offset = atof(tok + 2);
            else { fprintf(stderr, "y264: plan %s: unknown token '%s'\n", path, tok); fclose(f); return -1; }
        }
    }
    fclose(f);
    return 0;
}

/* --zones, x264's inline spelling of a plan: "start,end,option" zones joined   [x264-ok]
 * by '/', frames from zero, inclusive. Its help lists two options and both are
 * honoured: q=N becomes a fixed-QP zone (the cascade on top, as --qp has) and
 * b=F a QP offset of -6*log2(F), which is the step a bitrate multiple costs at
 * first order. Anything else is refused by name, never dropped. */
static int g_zones_cli, g_plan_cli;
static int parse_zones_arg(const char *arg)
{
    char *buf = strdup(arg);
    if (!buf) return -1;
    int n = 0, rc = 0;
    char *save = NULL;
    for (char *zs = strtok_r(buf, "/", &save); zs; zs = strtok_r(NULL, "/", &save)) {
        n++;
        int first, last, nread = 0;
        if (sscanf(zs, "%d,%d,%n", &first, &last, &nread) < 2 || !nread) {
            fprintf(stderr, "y264: --zones: zone %d '%s' is not start,end,option\n", n, zs);
            rc = -1; break;
        }
        const char *opt = zs + nread;
        if (first < 0 || last < first) {
            fprintf(stderr, "y264: --zones: zone %d '%s' needs 0 <= start <= end\n", n, zs);
            rc = -1; break;
        }
        if (strchr(opt, ',')) {
            fprintf(stderr, "y264: --zones: zone %d '%s' gives more than one option; "
                            "a zone takes one, q=<int> or b=<float>\n", n, zs);
            rc = -1; break;
        }
        yah264_zone_t z = { first, last, 0, 0.0 };
        char *end = NULL;
        if (!strncmp(opt, "q=", 2)) {
            long q = strtol(opt + 2, &end, 10);
            if (end == opt + 2 || *end || q < 0 || q > 51) {
                fprintf(stderr, "y264: --zones: zone %d '%s': q= takes a whole QP 0..51\n", n, zs);
                rc = -1; break;
            }
            z.flags = YAH264_ZONE_QP;
            z.qp_offset = (double)q;
        } else if (!strncmp(opt, "b=", 2)) {
            double b = strtod(opt + 2, &end);
            if (end == opt + 2 || *end || !isfinite(b) || b <= 0.0) {
                fprintf(stderr, "y264: --zones: zone %d '%s': b= takes a multiplier above 0\n", n, zs);
                rc = -1; break;
            }
            z.qp_offset = -6.0 * log2(b);
        } else {
            fprintf(stderr, "y264: --zones: zone %d '%s': '%s' is not supported; "
                            "a zone takes q=<int> (a fixed QP) or b=<float> (a bitrate multiplier)\n",
                    n, zs, opt);
            rc = -1; break;
        }
        for (int k = 0; k < g_nzones; k++)
            if (first <= g_zones[k].last && g_zones[k].first <= last) {
                fprintf(stderr, "y264: --zones: zone %d (%d..%d) overlaps frames %d..%d\n",
                        n, first, last, g_zones[k].first, g_zones[k].last);
                rc = -1; break;
            }
        if (rc) break;
        g_zones = xrealloc(g_zones, (size_t)(g_nzones + 1) * sizeof *g_zones);
        g_zones[g_nzones++] = z;
    }
    if (!rc && !n) { fprintf(stderr, "y264: --zones: no zones in '%s'\n", arg); rc = -1; }
    free(buf);
    return rc;
}

/* Frame file: one line per frame, "<frame> <type> <qp>", '#' comments. Frames
 * count from zero in input order. The type is one of I K i P B b and the QP is
 * absolute, or -1 for "the rate control decides"; a frame the file does not
 * name is left entirely to the encoder.
 *
 * `i` is refused rather than ignored: a forced non-IDR I frame isn't
 * supported (under --open-gop the encoder makes its other keyframes non-IDR
 * itself), and silently coding an IDR there would answer a different
 * question than the one the file asked. */
static int parse_qpfile(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "y264: cannot read qpfile %s\n", path); return -1; }
    char line[256]; int cap = 0, lineno = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        char *h = strchr(line, '#'); if (h) *h = 0;
        int frame, qp; char ty[16];
        int nf = sscanf(line, "%d %15s %d", &frame, ty, &qp);
        if (nf <= 0) continue;
        if (nf < 3) {
            fprintf(stderr, "y264: qpfile %s:%d: expected \"<frame> <type> <qp>\"\n", path, lineno);
            fclose(f); return -1;
        }
        if (frame < 0) {
            fprintf(stderr, "y264: qpfile %s:%d: frame %d is before the start of the stream\n",
                    path, lineno, frame);
            fclose(f); return -1;
        }
        if (qp < -1 || qp > 51) {
            fprintf(stderr, "y264: qpfile %s:%d: QP %d is outside 0..51 (-1 = the rate control decides)\n",
                    path, lineno, qp);
            fclose(f); return -1;
        }
        int type;
        if (ty[1]) type = -1;
        else switch (ty[0]) {
            case 'I': case 'K': type = YAH264_FORCE_IDR; break;
            case 'P': case 'p': type = YAH264_FORCE_P;   break;
            case 'B': case 'b': type = YAH264_FORCE_B;   break;
            case '-':           type = YAH264_FORCE_NONE; break;
            case 'i':
                fprintf(stderr, "y264: qpfile %s:%d: frame %d asks for a non-IDR I frame, "
                                "and a forced non-IDR I isn't supported: use I or K for an "
                                "IDR (under --open-gop the encoder makes the other keyframes "
                                "non-IDR itself)\n", path, lineno, frame);
                fclose(f); return -1;
            default: type = -1;
        }
        if (type < 0) {
            fprintf(stderr, "y264: qpfile %s:%d: unknown frame type '%s' (I K i P B b, or - for none)\n",
                    path, lineno, ty);
            fclose(f); return -1;
        }
        if (frame == 0 && type == YAH264_FORCE_B) {
            fprintf(stderr, "y264: qpfile %s:%d: frame 0 cannot be a B frame, it opens the stream\n",
                    path, lineno);
            fclose(f); return -1;
        }
        for (int i = 0; i < g_nforces; i++)
            if (g_forces[i].disp == frame) {
                fprintf(stderr, "y264: qpfile %s:%d: frame %d is named twice\n", path, lineno, frame);
                fclose(f); return -1;
            }
        if (g_nforces == cap) { cap = cap ? cap * 2 : 64; g_forces = xrealloc(g_forces, (size_t)cap * sizeof *g_forces); }
        g_forces[g_nforces++] = (yah264_frame_force_t){ frame, type, qp };
        if (type == YAH264_FORCE_IDR) g_force_idr = 1;
    }
    fclose(f);
    return 0;
}

/* Rebase the frame forces onto one GOP instance, exactly as apply_zones does.
 * A force on the instance's own first frame keeps its QP and drops an IDR it
 * does not need to ask for. */
static void apply_forces(yah264_encoder_t *e, int start, int end, int grid,
                         const unsigned char *keys)
{
    /* a two-pass segment's keyframes inside it, where the GOP split would
     * have started GOPs: the --keyint grid or the scan's key map */
    int nk = 0;
    for (int d = start + 1; (keys || grid > 0) && d < end; d++)
        nk += keys ? keys[d] : grid > 0 && d % grid == 0;
    if (!g_nforces && !nk) return;
    yah264_frame_force_t *f = xmalloc((size_t)(g_nforces + nk) * sizeof *f); int m = 0;
    for (int i = 0; i < g_nforces; i++) {
        int d = g_forces[i].disp;
        if (d < start || d >= end) continue;
        f[m] = g_forces[i];
        f[m].disp = d - start;
        if (f[m].disp == 0) {
            /* The instance opens on a key frame. An IDR asked for here is
 * already there and a P yields to it (the header says so); a B is the
 * one force a key frame cannot absorb, so it is refused by frame
 * number rather than quietly coded as an I. */
            if (f[m].type == YAH264_FORCE_B) {
                fprintf(stderr, "y264: frame %d cannot be coded as a B frame "
                                "(a key frame is placed here)\n", d);
                g_force_reject = 1;
                free(f);
                return;
            }
            f[m].type = YAH264_FORCE_NONE;
        }
        m++;
    }
    for (int d = start + 1; d < end && nk; d++) {
        if (!(keys ? keys[d] : grid > 0 && d % grid == 0))
            continue;
        int k = 0;
        while (k < m && f[k].disp != d - start) k++;
        if (k < m) {
            /* a key frame the GOP split would have placed here: as at a GOP's
             * first frame, a B can't be one */
            if (f[k].type == YAH264_FORCE_B) {
                fprintf(stderr, "y264: frame %d cannot be coded as a B frame "
                                "(a key frame is placed here)\n", d);
                g_force_reject = 1;
                free(f);
                return;
            }
            f[k].type = YAH264_FORCE_IDR;
        } else
            f[m++] = (yah264_frame_force_t){ d - start, YAH264_FORCE_IDR, -1 };
    }
    if (m && g_api->set_frame_forces(e, f, m) < 0) {
        fprintf(stderr, "y264: qpfile rejected on the GOP at %d\n", start);
        g_force_reject = 1;
    }
    free(f);
}

/* Rebase the plan onto one GOP instance (frames [start, end)) and hand it in;
 * the IDR flag is dropped for a zone starting at the instance's own first
 * frame (already an IDR) and kept elsewhere. */
static void apply_zones(yah264_encoder_t *e, int start, int end)
{
    if (!g_nzones) return;
    yah264_zone_t *z = xmalloc((size_t)g_nzones * sizeof *z); int m = 0;
    for (int i = 0; i < g_nzones; i++) {
        int a = g_zones[i].first, b = g_zones[i].last;
        if (b < start || a >= end) continue;
        z[m] = g_zones[i];
        z[m].first = a > start ? a - start : 0;
        z[m].last = (b < end - 1 ? b : end - 1) - start;
        if (a <= start) z[m].flags &= ~YAH264_ZONE_IDR;
        m++;
    }
    if (m && g_api->set_zones(e, z, m) < 0) fprintf(stderr, "y264: zones rejected on GOP at %d\n", start);
    free(z);
}

/* Per-frame stats join: the NALs of the encode calls, the display indices the
 * encoder emitted them for (coding order) and its decision records; one JSON
 * line per frame. `st_by` is indexed by display index within the instance. */
/* --- live control (docs/live-control.md) ----------------------------------
 * --control FILE is parsed whole at startup and queued before the first
 * frame; --control-fd N is read between frames as lines arrive. Applied
 * events are drained after every encode call: each is held for its frame's
 * --frame-stats line and, for --control-out, kept to be written sorted by
 * the frame it named once the encode ends. */
static const char *g_control_file;
static int g_control_fd = -1;
static const char *g_control_out;
static yah264_control_t *g_ctl_file_ev;
static int *g_ctl_file_line;
static int g_ctl_file_n, g_ctl_file_cap;
struct ctl_echo { int64_t frame; char text[160]; };
static struct ctl_echo *g_ctl_echo;       /* applied, not yet on a stats line */
static int g_ctl_echo_n, g_ctl_echo_cap;
static struct ctl_echo *g_ctl_rec;        /* applied, for --control-out */
static int g_ctl_rec_n, g_ctl_rec_cap;
static char g_ctl_fd_buf[4096];
static size_t g_ctl_fd_len;
static int g_ctl_fd_eof, g_ctl_fd_line, g_ctl_fd_hdr;

static const int ctl_log_kind_map[][2] = {
    { CTL_KIND_RATE, YAH264_CTL_RATE }, { CTL_KIND_CRF, YAH264_CTL_CRF },
    { CTL_KIND_QP_LIMITS, YAH264_CTL_QP_LIMITS }, { CTL_KIND_KEYFRAME, YAH264_CTL_KEYFRAME },
    { CTL_KIND_ZONE, YAH264_CTL_ZONE }, { CTL_KIND_FPS, YAH264_CTL_FPS },
    { CTL_KIND_PRESET, YAH264_CTL_PRESET }, { CTL_KIND_RESOLUTION, YAH264_CTL_RESOLUTION },
};

/* the shared parser's neutral event, as this library's */
static void ctl_from_log(const struct ctl_log_event *l, yah264_control_t *ev)
{
    yah264_control_init(ev, 0);
    for (size_t i = 0; i < sizeof ctl_log_kind_map / sizeof ctl_log_kind_map[0]; i++)
        if (ctl_log_kind_map[i][0] == l->kind) ev->kind = ctl_log_kind_map[i][1];
    ev->frame = l->frame == CTL_FRAME_NEXT ? YAH264_CTL_NEXT : l->frame;
    ev->bitrate_kbps = l->bitrate_kbps;
    ev->vbv_maxrate_kbps = l->vbv_maxrate_kbps;
    ev->vbv_bufsize_kbit = l->vbv_bufsize_kbit;
    ev->crf = l->crf;
    ev->qp_min = l->qp_min;
    ev->qp_max = l->qp_max;
    ev->last = l->last;
    ev->qp_offset = l->qp_offset;
    ev->fps_num = l->fps_num;
    ev->fps_den = l->fps_den;
    memcpy(ev->preset, l->preset, sizeof ev->preset);
    ev->width = l->width;
    ev->height = l->height;
}

static void ctl_format(const yah264_control_t *ev, char *buf, size_t n)
{
    struct ctl_log_event l;
    memset(&l, 0, sizeof l);
    for (size_t i = 0; i < sizeof ctl_log_kind_map / sizeof ctl_log_kind_map[0]; i++)
        if (ctl_log_kind_map[i][1] == ev->kind) l.kind = ctl_log_kind_map[i][0];
    l.frame = ev->frame;
    l.bitrate_kbps = ev->bitrate_kbps;
    l.vbv_maxrate_kbps = ev->vbv_maxrate_kbps;
    l.vbv_bufsize_kbit = ev->vbv_bufsize_kbit;
    l.crf = ev->crf;
    l.qp_min = ev->qp_min;
    l.qp_max = ev->qp_max;
    l.last = ev->last;
    l.qp_offset = ev->qp_offset;
    l.fps_num = ev->fps_num;
    l.fps_den = ev->fps_den;
    memcpy(l.preset, ev->preset, sizeof l.preset);
    l.width = ev->width;
    l.height = ev->height;
    ctl_log_format(&l, buf, n);
}

static int ctl_push(struct ctl_echo **a, int *n, int *cap, int64_t frame, const char *text)
{
    if (*n == *cap) {
        int nc = *cap ? 2 * *cap : 64;
        struct ctl_echo *q = realloc(*a, (size_t)nc * sizeof *q);
        if (!q) return -1;
        *a = q; *cap = nc;
    }
    (*a)[*n].frame = frame;
    snprintf((*a)[*n].text, sizeof (*a)[*n].text, "%s", text);
    (*n)++;
    return 0;
}

static int parse_control_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "y264: cannot open --control file '%s'\n", path); return -1; }
    char *line = NULL, err[160];
    size_t lcap = 0;
    ssize_t len;
    int ln = 0, seen = 0;
    int64_t last = -1;
    while ((len = getline(&line, &lcap, f)) >= 0) {
        ln++;
        if ((size_t)len != strlen(line)) {
            fprintf(stderr, "y264: --control %s:%d: the line contains a NUL byte\n", path, ln);
            free(line); fclose(f); return -1;
        }
        if (len > 1000) {
            fprintf(stderr, "y264: --control %s:%d: line too long\n", path, ln);
            free(line); fclose(f); return -1;
        }
        if (!seen) {
            int v = ctl_log_header(line);
            if (v < 0 || v > CTL_LOG_VERSION) {
                fprintf(stderr, "y264: --control %s:%d: unsupported log version (this build reads %d)\n",
                        path, ln, CTL_LOG_VERSION);
                free(line); fclose(f); return -1;
            }
            if (v > 0) { seen = 1; continue; }
        }
        struct ctl_log_event le;
        yah264_control_t ev;
        int r = ctl_log_parse(line, 0, &le, err, sizeof err);
        if (r > 0) ctl_from_log(&le, &ev);
        if (r < 0) {
            fprintf(stderr, "y264: --control %s:%d: %s\n", path, ln, err);
            free(line); fclose(f); return -1;
        }
        if (r == 0) continue;
        seen = 1;
        if (ev.frame < last) {
            fprintf(stderr, "y264: --control %s:%d: frame %lld is before the line above it (%lld); "
                    "frames must not decrease\n", path, ln, (long long)ev.frame, (long long)last);
            free(line); fclose(f); return -1;
        }
        last = ev.frame;
        if (g_ctl_file_n == g_ctl_file_cap) {
            int nc = g_ctl_file_cap ? 2 * g_ctl_file_cap : 256;
            yah264_control_t *q = realloc(g_ctl_file_ev, (size_t)nc * sizeof *q);
            if (q) g_ctl_file_ev = q;
            int *ql = q ? realloc(g_ctl_file_line, (size_t)nc * sizeof *ql) : NULL;
            if (ql) g_ctl_file_line = ql;
            if (!q || !ql) { free(line); fclose(f); return -1; }
            g_ctl_file_cap = nc;
        }
        g_ctl_file_ev[g_ctl_file_n] = ev;
        g_ctl_file_line[g_ctl_file_n++] = ln;
    }
    free(line);
    int bad = ferror(f);
    fclose(f);
    if (bad) {
        fprintf(stderr, "y264: cannot read --control file '%s'\n", path);
        return -1;
    }
    g_control_file = path;
    return 0;
}

/* an event whose frame the stream never reached; the first few by name */
static long g_ctl_unlanded;
static void control_unlanded_warn(const char *t)
{
    if (g_ctl_unlanded++ < 10)
        fprintf(stderr, "y264: warning: control \"%s\" never landed: the stream ended first\n", t);
}

/* --control events wait in the CLI and are fed to the encoder as frames go
 * by: every event for the frame about to be handed in, then up to this many
 * queued in all ahead of it, so a long log never fills the encoder's queue */
#define CTL_FILE_WINDOW 1024
/* what a --control log may hold so its feed always fits the encoder's queue
 * (its bounds are 4096 events for later frames and 1 << 20 in all; events
 * for the next frame count only toward the second): this many on one frame,
 * and this many rate and CRF events, which wait for their frame's rate
 * decision, within any span of this many frames */
#define CTL_FILE_FRAME_MAX 65536
#define CTL_FILE_RC_MAX    262144
#define CTL_FILE_RC_SPAN   4096
static int g_ctl_file_next;

static int64_t control_pending(yah264_encoder_t *enc, int64_t *next)
{
    yah264_status_t st;
    memset(&st, 0, sizeof st);
    st.size = (int)sizeof st;
    if (g_api->status(enc, &st) < 0) return 0;
    if (next) *next = st.next_frame;
    return st.controls_pending;
}

/* queue the next file event: 0, or the encoder's refusal */
static int control_feed_one(yah264_encoder_t *enc)
{
    yah264_control_t ev = g_ctl_file_ev[g_ctl_file_next];
    int r = g_api->control(enc, &ev);
    if (r == YAH264_CTL_OK) g_ctl_file_next++;
    return r;
}

static int control_feed_fail(int r)
{
    fprintf(stderr, "y264: --control %s:%d: refused: %s\n", g_control_file,
            g_ctl_file_line[g_ctl_file_next], yah264_control_strerror(r));
    return -1;
}

/* before each hand-in: what lands on the next frame, then the window, which
 * waits when the queue is full. The log was checked whole up front, so the
 * encoder refuses none of it. */
static int control_feed_file(yah264_encoder_t *enc)
{
    if (g_ctl_file_next >= g_ctl_file_n) return 0;
    int64_t next = 0;
    int64_t q = control_pending(enc, &next);
    while (g_ctl_file_next < g_ctl_file_n && g_ctl_file_ev[g_ctl_file_next].frame <= next) {
        int r = control_feed_one(enc);
        if (r != YAH264_CTL_OK) return control_feed_fail(r);
        q++;
    }
    for (; g_ctl_file_next < g_ctl_file_n && q < CTL_FILE_WINDOW; q++) {
        int r = control_feed_one(enc);
        if (r == YAH264_CTL_EFULL) break;
        if (r != YAH264_CTL_OK) return control_feed_fail(r);
    }
    return 0;
}

/* the whole --control log checked against the encoder before the outputs
 * are cut, and against what its queue can hold, then the first of it queued */
static int control_start_file(yah264_encoder_t *enc)
{
    if (!g_ctl_file_n) return 0;
    int bad = -1;
    int r = g_api->control_check(enc, g_ctl_file_ev, g_ctl_file_n, &bad);
    if (r != YAH264_CTL_OK) {
        if (bad >= 0)
            fprintf(stderr, "y264: --control %s:%d: refused: %s\n", g_control_file,
                    g_ctl_file_line[bad], yah264_control_strerror(r));
        else
            fprintf(stderr, "y264: --control %s: %s\n", g_control_file, yah264_control_strerror(r));
        return -1;
    }
    /* frames do not decrease down the file, so both counts are one pass */
    for (int i = 0, same = 0, rc = 0, lo = 0; i < g_ctl_file_n; i++) {
        const yah264_control_t *ev = &g_ctl_file_ev[i];
        same = i && ev->frame == g_ctl_file_ev[i - 1].frame ? same + 1 : 1;
        if (ev->kind == YAH264_CTL_RATE || ev->kind == YAH264_CTL_CRF) {
            rc++;
            while (ev->frame - g_ctl_file_ev[lo].frame >= CTL_FILE_RC_SPAN) {
                rc -= g_ctl_file_ev[lo].kind == YAH264_CTL_RATE || g_ctl_file_ev[lo].kind == YAH264_CTL_CRF;
                lo++;
            }
        }
        if (same > CTL_FILE_FRAME_MAX || rc > CTL_FILE_RC_MAX) {
            fprintf(stderr, "y264: --control %s:%d: refused: more events %s than the encoder's "
                    "queue holds (%d on one frame, %d rate and CRF events in %d frames)\n",
                    g_control_file, g_ctl_file_line[i],
                    same > CTL_FILE_FRAME_MAX ? "on this frame" : "this close together",
                    CTL_FILE_FRAME_MAX, CTL_FILE_RC_MAX, CTL_FILE_RC_SPAN);
            return -1;
        }
    }
    return control_feed_file(enc);
}

/* an fd event against the file events not yet fed, which were checked
 * without it: refuse it if it would make any of them fail later */
static int control_fd_conflict(yah264_encoder_t *enc, const yah264_control_t *ev)
{
    static yah264_control_t *buf;
    static int cap;
    int kind = ev->kind;
    if (kind != YAH264_CTL_RATE && kind != YAH264_CTL_QP_LIMITS && kind != YAH264_CTL_ZONE)
        return g_api->control_check(enc, ev, 1, &(int){ 0 });
    int n = 1;
    for (int i = g_ctl_file_next; i < g_ctl_file_n; i++)
        n += g_ctl_file_ev[i].kind == kind;
    if (n > cap) {
        yah264_control_t *nb = realloc(buf, (size_t)n * sizeof *nb);
        if (!nb) return YAH264_CTL_ENOMEM;
        buf = nb; cap = n;
    }
    buf[0] = *ev;
    for (int i = g_ctl_file_next, k = 1; i < g_ctl_file_n; i++)
        if (g_ctl_file_ev[i].kind == kind) buf[k++] = g_ctl_file_ev[i];
    int bad = -1;
    return g_api->control_check(enc, buf, n, &bad);
}

/* file events whose frame the stream never reached, said as the encoder's are */
static void control_file_unlanded(void)
{
    for (; g_ctl_file_next < g_ctl_file_n; g_ctl_file_next++) {
        char t[160];
        ctl_format(&g_ctl_file_ev[g_ctl_file_next], t, sizeof t);
        control_unlanded_warn(t);
    }
    if (g_ctl_unlanded > 10)
        fprintf(stderr, "y264: warning: %ld control events in all never landed\n", g_ctl_unlanded);
}

/* one --control-fd line, NUL-terminated at its end: -1 stops the encode */
static int control_fd_line(yah264_encoder_t *enc, const char *ln, size_t len)
{
    g_ctl_fd_line++;
    if (memchr(ln, 0, len)) {
        fprintf(stderr, "y264: --control-fd: line %d contains a NUL byte\n", g_ctl_fd_line);
        return -1;
    }
    char err[160];
    if (!g_ctl_fd_hdr) {
        int v = ctl_log_header(ln);
        if (v < 0 || v > CTL_LOG_VERSION) {
            fprintf(stderr, "y264: --control-fd: line %d: unsupported log version "
                    "(this build reads %d)\n", g_ctl_fd_line, CTL_LOG_VERSION);
            return -1;
        }
        if (v > 0) { g_ctl_fd_hdr = 1; return 0; }
    }
    struct ctl_log_event le;
    int r = ctl_log_parse(ln, 1, &le, err, sizeof err);
    if (r < 0) {
        fprintf(stderr, "y264: --control-fd: line %d: %s\n", g_ctl_fd_line, err);
        return -1;
    }
    if (r == 0) return 0;
    g_ctl_fd_hdr = 1;
    yah264_control_t ev;
    ctl_from_log(&le, &ev);
    int64_t named = ev.frame, next = 0;
    int64_t pending = control_pending(enc, &next);
    int64_t at = named >= 0 ? named : next;
    /* the file's events up to its frame go first, if they fit the window;
     * an fd line never pushes the file past it */
    int c = YAH264_CTL_OK, k = 0;
    while (g_ctl_file_next + k < g_ctl_file_n && g_ctl_file_ev[g_ctl_file_next + k].frame <= at) k++;
    if (k && pending + k > CTL_FILE_WINDOW) c = YAH264_CTL_EFULL;
    while (c == YAH264_CTL_OK && k-- > 0) {
        int r = control_feed_one(enc);
        if (r == YAH264_CTL_EFULL) c = r;
        else if (r != YAH264_CTL_OK) return control_feed_fail(r);
    }
    if (c == YAH264_CTL_OK && g_ctl_file_next < g_ctl_file_n) c = control_fd_conflict(enc, &ev);
    if (c == YAH264_CTL_OK) c = g_api->control(enc, &ev);
    if (c != YAH264_CTL_OK) {
        if (named >= 0)
            fprintf(stderr, "y264: warning: --control-fd: line %d (frame %lld): skipped: %s\n",
                    g_ctl_fd_line, (long long)named, yah264_control_strerror(c));
        else
            fprintf(stderr, "y264: warning: --control-fd: line %d: skipped: %s\n",
                    g_ctl_fd_line, yah264_control_strerror(c));
    }
    return 0;
}

/* lines taken from the descriptor before each frame, so a flood of them
 * cannot hold the encode up; the rest wait in the pipe */
#define CTL_FD_LINES_PER_FRAME 64

/* --control-fd: the complete lines available now, without waiting.
 * Returns -1 on a malformed line or a descriptor that went bad. */
static int control_poll_fd(yah264_encoder_t *enc)
{
    if (g_control_fd < 0 || g_ctl_fd_eof) return 0;
    int taken = 0;
    for (;;) {
        char *nl;
        while (taken < CTL_FD_LINES_PER_FRAME && (nl = memchr(g_ctl_fd_buf, '\n', g_ctl_fd_len))) {
            *nl = 0;
            size_t used = (size_t)(nl - g_ctl_fd_buf) + 1;
            if (control_fd_line(enc, g_ctl_fd_buf, used - 1) < 0) return -1;
            memmove(g_ctl_fd_buf, nl + 1, g_ctl_fd_len - used);
            g_ctl_fd_len -= used;
            taken++;
        }
        if (taken >= CTL_FD_LINES_PER_FRAME) return 0;
        if (g_ctl_fd_len == sizeof g_ctl_fd_buf - 1) {
            fprintf(stderr, "y264: --control-fd: line %d too long\n", g_ctl_fd_line + 1);
            return -1;
        }
        struct pollfd pf = { g_control_fd, POLLIN, 0 };
        int pr = poll(&pf, 1, 0);
        if (pr < 0 && errno == EINTR) continue;
        if (pr > 0 && (pf.revents & (POLLNVAL | POLLERR))) {
            fprintf(stderr, "y264: --control-fd: descriptor %d is no longer readable\n", g_control_fd);
            return -1;
        }
        if (pr <= 0 || !(pf.revents & (POLLIN | POLLHUP))) return 0;
        ssize_t k = read(g_control_fd, g_ctl_fd_buf + g_ctl_fd_len, sizeof g_ctl_fd_buf - 1 - g_ctl_fd_len);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
        if (k < 0) {
            fprintf(stderr, "y264: --control-fd: cannot read descriptor %d (%s)\n",
                    g_control_fd, strerror(errno));
            return -1;
        }
        if (k == 0) {                           /* end of input: an unterminated last line counts */
            g_ctl_fd_eof = 1;
            if (g_ctl_fd_len) {
                g_ctl_fd_buf[g_ctl_fd_len] = 0;
                size_t n = g_ctl_fd_len;
                g_ctl_fd_len = 0;
                if (control_fd_line(enc, g_ctl_fd_buf, n) < 0) return -1;
            }
            return 0;
        }
        g_ctl_fd_len += (size_t)k;
    }
}

/* the descriptor's flags as the CLI found them, put back at exit (it may be
 * a shared stdin) */
static int g_ctl_fd_flags = -1;
static void control_fd_restore(void)
{
    if (g_control_fd >= 0 && g_ctl_fd_flags >= 0) fcntl(g_control_fd, F_SETFL, g_ctl_fd_flags);
}

/* --control-fd must name an open descriptor that can be read */
static int control_fd_open(void)
{
    if (g_control_fd < 0) return 0;
    int fl = fcntl(g_control_fd, F_GETFL);
    if (fl < 0 || (fl & O_ACCMODE) == O_WRONLY) {
        fprintf(stderr, "y264: --control-fd %d: %s\n", g_control_fd,
                fl < 0 ? "not an open descriptor" : "opened for writing only");
        return -1;
    }
    g_ctl_fd_flags = fl;
    if (fcntl(g_control_fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        fprintf(stderr, "y264: --control-fd %d: cannot make it non-blocking (%s)\n",
                g_control_fd, strerror(errno));
        return -1;
    }
    atexit(control_fd_restore);
    return 0;
}

/* take what the encoder applied since the last call; -1 when a record
 * --control-out or the echo needed was lost */
static int control_drain(yah264_encoder_t *enc)
{
    yah264_control_t done[32];
    int n;
    do {
        for (int i = 0; i < 32; i++) yah264_control_init(&done[i], 0);
        n = g_api->controls_applied(enc, done, 32);
        if (n < 0) {                    /* records were lost; what is left still drains */
            if (g_control_out || g_frame_stats) {
                fprintf(stderr, "y264: applied control events were lost, so %s would be incomplete\n",
                        g_control_out ? "--control-out" : "the --frame-stats echo");
                return -1;
            }
            fprintf(stderr, "y264: warning: some applied control events were not reported\n");
            n = 32;
            continue;
        }
        for (int i = 0; i < n; i++) {
            char t[160];
            ctl_format(&done[i], t, sizeof t);
            if (done[i].applied_frame < 0) {
                control_unlanded_warn(t);
                continue;
            }
            if ((g_frame_stats && ctl_push(&g_ctl_echo, &g_ctl_echo_n, &g_ctl_echo_cap,
                                           done[i].applied_frame, t) < 0)
                || (g_control_out && ctl_push(&g_ctl_rec, &g_ctl_rec_n, &g_ctl_rec_cap, done[i].frame, t) < 0)) {
                fprintf(stderr, "y264: out of memory keeping the applied control events\n");
                return -1;
            }
        }
    } while (n == 32);
    return 0;
}

static int control_write_out(void)
{
    if (!g_control_out) return 0;
    /* stable by named frame: an index tiebreak, since qsort isn't stable */
    struct { struct ctl_echo e; int i; } *v = malloc((size_t)(g_ctl_rec_n ? g_ctl_rec_n : 1) * sizeof *v);
    if (!v) return -1;
    for (int i = 0; i < g_ctl_rec_n; i++) { v[i].e = g_ctl_rec[i]; v[i].i = i; }
    for (int i = 1; i < g_ctl_rec_n; i++)           /* insertion sort: stable, and logs are short */
        for (int k = i; k > 0 && v[k].e.frame < v[k - 1].e.frame; k--) {
            __typeof__(v[0]) t = v[k]; v[k] = v[k - 1]; v[k - 1] = t;
        }
    FILE *f = fopen(g_control_out, "w");
    if (!f) { free(v); fprintf(stderr, "y264: cannot write --control-out '%s'\n", g_control_out); return -1; }
    fprintf(f, "#livectl %d\n", CTL_LOG_VERSION);
    for (int i = 0; i < g_ctl_rec_n; i++) fprintf(f, "%s\n", v[i].e.text);
    free(v);
    int bad = ferror(f) | (fclose(f) != 0);
    if (bad) fprintf(stderr, "y264: error writing --control-out '%s'\n", g_control_out);
    return bad ? -1 : 0;
}

/* the ", \"control\": [...]" tail of frame d's stats line, if any landed there */
static void control_echo_tail(FILE *out, int64_t d)
{
    int first = 1, w = 0;
    for (int i = 0; i < g_ctl_echo_n; i++) {
        if (g_ctl_echo[i].frame != d) { g_ctl_echo[w++] = g_ctl_echo[i]; continue; }
        fprintf(out, first ? ", \"control\": [\"%s\"" : ", \"%s\"", g_ctl_echo[i].text);
        first = 0;
    }
    if (!first) fputc(']', out);
    g_ctl_echo_n = w;
}

static int is_slice_nal(const yah264_nal_t *n)
{
    return n->type == YAH264_NAL_SLICE || n->type == YAH264_NAL_SLICE_IDR;
}

/* the slice data after a slice NAL's header, past the start code */
static const uint8_t *slice_data(const yah264_nal_t *n, size_t *left)
{
    size_t i = 0;
    while (i < n->size && n->payload[i] == 0) i++;
    if (i + 2 >= n->size) { *left = 0; return NULL; }
    *left = n->size - (i + 2);
    return n->payload + i + 2;
}

/* first_mb_in_slice is the slice header's first ue(v), and 0 codes as a lone
 * 1 bit, so a slice opens a picture exactly when that bit is set */
static int slice_opens_picture(const yah264_nal_t *n)
{
    size_t left;
    const uint8_t *b = slice_data(n, &left);
    return b && (b[0] & 0x80);
}

/* the picture's slice type as I, P or B, from the ue(v) that follows a zero
 * first_mb_in_slice. Two bytes hold it: the type is at most 9, seven bits,
 * and the first byte is nonzero, so no emulation byte can sit inside it. */
static char picture_slice_type(const yah264_nal_t *n)
{
    size_t left;
    const uint8_t *b = slice_data(n, &left);
    if (!b || left < 2) return '?';
    unsigned v = ((unsigned)b[0] << 8 | b[1]) << 1 & 0xffff;   /* drop first_mb's bit */
    int z = 0;
    while (z < 4 && !(v & 0x8000)) { z++; v <<= 1; }
    if (z == 4) return '?';
    unsigned t = (1u << z) - 1 + ((v & 0x7fff) >> (15 - z));
    return "PBI??"[t % 5];
}

/* one frame's slice bytes, gathered from the NALs of one or more encode calls */
struct fst_frame {
    long bytes, fbytes[2];
    char ftype[2];
    int idr_nal;
};

/* what --frame-stats carries between encode calls of one encoder instance.
 * With frame threads a call can end between the two fields of a pair (it
 * returns the last field of one frame and the first of the next), and the
 * display index for a frame can arrive in a different call from its NALs, so
 * the open frame, the closed frames still waiting for an index and the
 * indices still waiting for a frame all live here. */
struct fst_carry {
    int pic;                    /* pictures seen in the open frame */
    struct fst_frame open;
    struct fst_frame *done; int ndone, done_cap;
    int *dq; int nq, dq_cap;
    int lost;                   /* frames dropped from the join: no memory, a call not seen */
};

/* anything left here at the end of an encode is a frame whose line was never
 * written or was written against the wrong index: say so rather than leave a
 * stats file that reads right and is shifted */
static void fst_carry_free(struct fst_carry *c)
{
    int n = c->ndone + c->nq + (c->pic != 0) + c->lost;
    if (n)
        fprintf(stderr, "y264: --frame-stats: %d frame(s) unmatched; the stats file may be shifted\n", n);
    free(c->done);
    free(c->dq);
    memset(c, 0, sizeof *c);
}

static void fst_close(struct fst_carry *c)
{
    if (c->ndone == c->done_cap) {
        int nc = c->done_cap ? 2 * c->done_cap : 16;
        struct fst_frame *q = realloc(c->done, (size_t)nc * sizeof *q);
        if (!q) { c->pic = 0; c->lost++; return; }
        c->done = q; c->done_cap = nc;
    }
    c->done[c->ndone++] = c->open;
    c->pic = 0;
}

/* one line per frame, in coding order. The library hands out one record and
 * one display index per frame, but a sliced picture is several NALs and a
 * field-coded frame two pictures, so the NALs are grouped by picture start
 * (two per frame under field coding) and bytes summed over the group: the
 * lines then total the stream's slice payload. A frame is written once all
 * of its pictures are in and its display index has come out. type, idr, ref
 * and qp are the first field's, since that is the record the library keeps;
 * "fields" carries each field's own type and bytes, where an IDR frame's
 * second field shows as the P field it is. */
static void frame_stats_emit(FILE *out, yah264_encoder_t *e, struct fst_carry *c,
                             const yah264_nal_t *nal, int cnt,
                             yah264_frame_stats_t *st_by, int nst, int base, int gop, int k)
{
    yah264_frame_stats_t st[128];
    int m = g_api->frame_stats(e, st, 128);
    for (int i = 0; i < m; i++) if (st[i].disp >= 0 && st[i].disp < nst) st_by[st[i].disp] = st[i];
    int ppf = g_field_coded ? 2 : 1;
    for (int i = 0; i < cnt; i++) {
        if (!is_slice_nal(&nal[i])) continue;
        if (slice_opens_picture(&nal[i])) {
            if (c->pic == ppf) fst_close(c);
            if (c->pic == 0) {
                memset(&c->open, 0, sizeof c->open);
                c->open.ftype[0] = c->open.ftype[1] = '?';
                c->open.idr_nal = nal[i].type == YAH264_NAL_SLICE_IDR;
            }
            c->open.ftype[c->pic++] = picture_slice_type(&nal[i]);
        }
        if (c->pic == 0) continue;  /* a slice before any picture start: nothing to join */
        c->open.bytes += (long)nal[i].size;
        c->open.fbytes[c->pic - 1] += (long)nal[i].size;
    }
    /* a call never ends inside a picture, so a frame with all its pictures
     * is complete here */
    if (c->pic == ppf) fst_close(c);
    for (;;) {
        if (c->nq + 128 > c->dq_cap) {
            int nc = c->dq_cap ? 2 * c->dq_cap : 256;
            int *q = realloc(c->dq, (size_t)nc * sizeof *q);
            if (!q) break;
            c->dq = q; c->dq_cap = nc;
        }
        int got = g_api->frame_order(e, c->dq + c->nq, 128);
        c->nq += got;
        if (got < 128) break;
    }
    int n = c->ndone < c->nq ? c->ndone : c->nq;
    if (n == 0)
        return;
    for (int j = 0; j < n; j++) {
        const struct fst_frame *f = &c->done[j];
        int d = c->dq[j];
        const yah264_frame_stats_t *r = d >= 0 && d < nst ? &st_by[d] : NULL;
        fprintf(out, "{\"frame\": %d, \"gop\": %d, \"type\": \"%c\", \"idr\": %d, \"ref\": %d, \"qp\": %d, \"bytes\": %ld, \"k\": %d",
                base + d, gop, r ? "IPB"[r->type] : '?', r ? r->is_idr : f->idr_nal,
                r ? r->is_ref : -1, r ? r->qp : -1, f->bytes, k);
        if (ppf == 2)
            fprintf(out, ", \"fields\": [{\"type\": \"%c\", \"bytes\": %ld}, {\"type\": \"%c\", \"bytes\": %ld}]",
                    f->ftype[0], f->fbytes[0], f->ftype[1], f->fbytes[1]);
        if (g_ctl_echo_n) control_echo_tail(out, base + d);
        fputs("}\n", out);
    }
    memmove(c->done, c->done + n, (size_t)(c->ndone - n) * sizeof *c->done);
    c->ndone -= n;
    memmove(c->dq, c->dq + n, (size_t)(c->nq - n) * sizeof *c->dq);
    c->nq -= n;
}
static int g_vs_set, g_y4m_full_range = -1;
/* The VUI colour codes by name. Each H.273 code takes the spelling the
 * reference encoder's CLI documents and the one ffmpeg prints, so a value
 * read off ffprobe or copied from a reference command line works here
 * unchanged. Names match without regard to case (ffmpeg writes gbr where
 * the reference writes GBR). The extras at the end of each list (bt2020 as a
 * matrix, pq, hlg, bt601, srgb) are this CLI's own older spellings and stay
 * accepted. */
struct colour_name { const char *name; int code; };
static const struct colour_name colour_prim_names[] = {
    { "bt709", 1 }, { "undef", 2 }, { "unknown", 2 }, { "unspecified", 2 },
    { "bt470m", 4 }, { "bt470bg", 5 }, { "smpte170m", 6 }, { "smpte240m", 7 },
    { "film", 8 }, { "bt2020", 9 }, { "smpte428", 10 }, { "smpte428_1", 10 },
    { "smpte431", 11 }, { "smpte432", 12 }, { "ebu3213", 22 }, { "jedec-p22", 22 },
    { "bt601", 6 }, { "srgb", 1 }, { "iec61966-2-1", 1 }, { NULL, 0 }
};
static const struct colour_name colour_trc_names[] = {
    { "bt709", 1 }, { "undef", 2 }, { "unknown", 2 }, { "unspecified", 2 },
    { "bt470m", 4 }, { "gamma22", 4 }, { "bt470bg", 5 }, { "gamma28", 5 },
    { "smpte170m", 6 }, { "smpte240m", 7 }, { "linear", 8 },
    { "log100", 9 }, { "log", 9 }, { "log316", 10 }, { "log_sqrt", 10 },
    { "iec61966-2-4", 11 }, { "iec61966_2_4", 11 }, { "bt1361e", 12 }, { "bt1361", 12 },
    { "iec61966-2-1", 13 }, { "iec61966_2_1", 13 }, { "srgb", 13 },
    { "bt2020-10", 14 }, { "bt2020_10bit", 14 }, { "bt2020-12", 15 }, { "bt2020_12bit", 15 },
    { "smpte2084", 16 }, { "pq", 16 }, { "smpte428", 17 }, { "smpte428_1", 17 },
    { "arib-std-b67", 18 }, { "hlg", 18 },
    { "bt601", 6 }, { "bt2020", 14 }, { NULL, 0 }
};
static const struct colour_name colour_matrix_names[] = {
    { "gbr", 0 }, { "rgb", 0 }, { "bt709", 1 }, { "undef", 2 }, { "unknown", 2 },
    { "unspecified", 2 }, { "fcc", 4 }, { "bt470bg", 5 }, { "smpte170m", 6 },
    { "smpte240m", 7 }, { "ycgco", 8 }, { "ycocg", 8 },
    { "bt2020nc", 9 }, { "bt2020_ncl", 9 }, { "bt2020c", 10 }, { "bt2020_cl", 10 },
    { "smpte2085", 11 }, { "chroma-derived-nc", 12 }, { "chroma-derived-c", 13 },
    { "ictcp", 14 }, { "ipt-c2", 15 }, { "ycgco-re", 16 }, { "ycgco-ro", 17 },
    { "bt601", 6 }, { "bt2020", 9 }, { "srgb", 0 }, { "iec61966-2-1", 0 }, { NULL, 0 }
};

/* -1 for a name the option doesn't know, or for anything but all digits
 * making a number in H.273's 0..255. */
static int colour_code(const char *opt, const char *v)
{
    if (v[0] >= '0' && v[0] <= '9') {
        char *end;
        long n = strtol(v, &end, 10);
        return *end || n > 255 ? -1 : (int)n;
    }
    const struct colour_name *t = !strcmp(opt, "--colorprim") ? colour_prim_names
                                : !strcmp(opt, "--transfer") ? colour_trc_names
                                : colour_matrix_names;
    for (; t->name; t++)
        if (!strcasecmp(v, t->name)) return t->code;
    return -1;
}
/* H.273 leaves these unassigned. The encoder writes 2 in place of a 0
 * primaries or transfer, and any other as given; either way it is worth
 * saying, since no player will know what the stream means. */
static void colour_reserved_warn(const char *opt, int code)
{
    int prim = !strcmp(opt, "--colorprim"), tr = !strcmp(opt, "--transfer");
    int reserved = code == 3 ||
        (prim ? code == 0 || (code >= 13 && code <= 21) || code > 22
         : tr ? code == 0 || code > 18
         : code > 17);
    if (reserved)
        fprintf(stderr, "y264: warning: %s %d is reserved in H.273; written as %d\n",
                opt, code, (prim || tr) && code == 0 ? 2 : code);
}

static void apply_video_signal(yah264_encoder_t *e)
{
    if (!e) return;
    yah264_video_signal_t vs = g_vs;
    if (!g_vs_set && g_y4m_full_range < 0) return;
    if (g_y4m_full_range >= 0 && !g_vs_set) vs.full_range = g_y4m_full_range;
    else if (g_y4m_full_range >= 0 && g_vs.full_range == 0 && g_y4m_full_range == 1) vs.full_range = 1;
    g_api->set_video_signal(e, &vs);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "y264 (yah264) %s - H.264/AVC encoder\n"
        "usage: %s --input-y4m <in.y4m|-> [-o <out.264|->] [options]\n"
        "  --input-y4m PATH   Y4M input, '-' for stdin\n"
        "  --input-raw PATH   headerless planar YUV, '-' for stdin. Needs\n"
        "                     --input-res; --input-csp, --fps and --input-range\n"
        "                     supply what a Y4M header would have said.\n"
        "  --input-res WxH    raw input geometry (required with --input-raw)\n"
        "  --input-csp NAME   i420 (default), i422, i444, each optionally with a\n"
        "                     p10 suffix -- raw input has no C tag, so the depth\n"
        "                     travels with the format and there is no --input-depth\n"
        "  --fps N[/D]        raw input frame rate (default 25; decimals ok)\n"
        "  --input-range full|limited   VUI colour range of the raw input\n"
        "  --seek N           drop the first N input frames\n"
        "  --crop-rect L,T,R,B  crop the input before encoding, in luma samples\n"
        "  -v, --verbose / --quiet / --log-level error|warning|info|debug\n"
        "                     how much this prints on stderr. Errors always\n"
        "                     print. -v adds the resolved settings line.\n"
        "  --no-progress      no progress line (it only appears on a terminal)\n"
        "  -o, --output PATH  Annex-B output, '-' for stdout (default: -)\n"
        "  (bare default mirrors x264 medium's tool-set: --preset medium --cabac\n"   /* x264-ok */
        "   --ref 3 --bframes 3 --transform-8x8, so `y264 --input-y4m in.y4m` is\n"
        "   directly comparable to `x264 in.y4m`; --aq-strength 0.25 and --psy-rd\n"   /* x264-ok */
        "   2.0 differ on purpose.)\n"
        "  --preset NAME      ultrafast..medium..veryslow..placebo; sets subme,\n"
        "                     subpel, ref, lookahead and more. Default = medium\n"
        "                     (x264-match); veryslow/placebo are the max-quality tier.\n"   /* x264-ok */
        "  -q, --qp N         constant QP, 0..51 (default 26)\n"
        "  -B, --bitrate N    target average bitrate in kbit/s (single-pass ABR)\n"
        "  --crf N            constant rate factor, 0.1..51 (constant quality)\n"
        "  --vbv-maxrate N    VBV peak bitrate in kbit/s (with --vbv-bufsize)\n"
        "  --vbv-bufsize N    VBV buffer size in kbit\n"
        "  -p, --pass N       multi-pass: 1 = analysis (writes stats), 2 = final\n"
        "                     (reads them), 3 = read AND write, so a further pass\n"
        "                     refines against a real encode. Pair with --bitrate.\n"
        "                     Run every pass at one thread, or every pass at more.\n"
        "  --stats PATH       2-pass stats file (default yah264.stats)\n"
        "  (--qp, --bitrate and --crf each select a rate-control mode. Give more\n"
        "   than one and the LAST on the command line wins, as in x264; what the\n"   /* x264-ok */
        "   others still do, or no longer do, is named on stderr. --pass is not a\n"
        "   mode of its own: it targets --bitrate.)\n"
        "  -I, --keyint N     max frames between IDR keyframes (default 250)\n"
        "  -i, --min-keyint N min frames between IDRs; a scene cut closer than\n"
        "                     this is not promoted (0/auto = keyint/10)\n"
        "  --scenecut N       how aggressively to insert extra keyframes\n"
        "                     (default 40; 0 = off, same as --no-scenecut)\n"
        "  --no-scenecut      never insert extra keyframes; only --keyint places\n"
        "                     IDRs. Also makes the cut-aware GOP split a no-op\n"
        "  --open-gop         every keyframe but the first and the forced ones\n"
        "                     (--plan idr, --qpfile I/K) is a non-IDR I picture\n"
        "                     with a recovery_point SEI -- the --keyint cadence and\n"
        "                     the adaptive scene cuts alike: the B frames before it\n"
        "                     keep referencing the anchor behind it, the DPB is not\n"
        "                     flushed and POC runs on. One sequence end to end, so\n"
        "                     the encode is ONE GOP instance and --threads spends\n"
        "                     its budget on the row wavefront instead. Needs a\n"
        "                     known frame count above one thread; refused with\n"
        "                     --stitchable. --no-open-gop is the default.\n",
        yah264_version(), argv0);
    fprintf(stderr,
        "  --intra-refresh    no keyframe after the first: a column of intra\n"
        "                     macroblocks sweeps the picture once every --keyint\n"
        "                     frames, each sweep opens with a recovery_point SEI,\n"
        "                     and no frame carries a keyframe's bitrate spike.\n"
        "                     P frames only (--bframes becomes 0), no scene-cut\n"
        "                     keyframes, one encoder instance (--threads runs the\n"
        "                     row wavefront). Refused with --open-gop, --cut-split,\n"
        "                     --shot-crf, --hw, --stitchable and field coding.\n");
    /* Split here only because one literal for the whole thing runs past the
 * 4095 bytes ISO C99 guarantees a compiler will take. */
    fprintf(stderr,
        "  --threads N        total thread budget, split between GOP workers and\n"
        "                     row wavefronts (0/auto = min(cores, 24); on Linux\n"
        "                     the affinity mask and cgroup quota cap the cores).\n"
        "                     The threaded path streams the input. From a file each\n"
        "                     GOP in flight holds 16 frames of read-ahead; from a\n"
        "                     pipe the window is (--threads + 1) x --keyint frames\n"
        "                     at w*h*1.5 bytes each (Y264_STREAM_WINDOW overrides\n"
        "                     the count), and a window needing more than half of\n"
        "                     RAM (physical, or a lower cgroup limit) is refused\n"
        "                     rather than OOM-killed\n"
        "                     (Y264_MAX_INPUT_MB sets that limit directly).\n"
        "                     --dump-recon forces the serial path (4:2:0, 4:2:2 and\n"
        "                     4:4:4 all thread). A --threads that cannot be honoured\n"
        "                     says so on stderr instead of silently encoding on one.\n"
        "  --max-memory MIB   memory budget for the threaded encode (default half\n"
        "                     of RAM). Each GOP worker is a whole encoder\n"
        "                     (~0.5 GiB at 1080p, ~1.7 at 2160p); fewer run at\n"
        "                     once, with wider wavefronts, when they would not fit.\n");
    fprintf(stderr,
        "  --hw MODE         off (default) | auto | videotoolbox: encode with the\n"
        "                     Mac's hardware H.264 encoder through VideoToolbox.\n"
        "                     auto falls back to yah264 with one warning when the\n"
        "                     hardware refuses; videotoolbox fails instead. The\n"
        "                     stream is the hardware's; options it cannot honour\n"
        "                     are listed once at open (--hw-strict makes that an\n"
        "                     error). 4:2:0 8-bit only.\n"
        "  --frames N         stop after N frames (0 = all)\n"
        "  --aq-strength F    variance adaptive quantization strength (0 = off;\n"
        "                     default 0.25 for CRF/ABR/2-pass, off for pure CQP;\n"
        "                     x264's default is 1.0)\n"   /* x264-ok */
        "  --rc-lookahead N   mb-tree lookahead window in frames (default from\n"
        "                     --preset, medium = 40; 0 = off; at most 64, a larger\n"
        "                     value runs at 64)\n"
        "  --sync-lookahead N frames of input buffered so the lookahead runs on\n"
        "                     its own thread ahead of the encode. Costs exactly N\n"
        "                     frames of latency and never changes a bit. Default\n"
        "                     auto = bframes+1 (1 at superfast, 2 at ultrafast)\n"
        "                     once the wavefront pool is wide enough to run a\n"
        "                     chain against, else 0. N=0 disables\n"
        "                     (also set by --tune zerolatency)\n"
        "  --b-adapt N        adaptive B placement, 0 = fixed cadence (default 1)\n"
        "  --b-bias N         lean the adaptive B placement toward more B frames\n"
        "                     (positive) or fewer (negative), -100..100 (default 0).\n"
        "                     100 keeps a B wherever anything predicts it better\n"
        "                     than intra; -100 codes no B frames at all.\n"
        "  --psy-rd F         psychovisual RD strength (0 = off); no effect at\n"
        "                     --subme 1\n"
        "  --psy-trellis F    psy-trellis strength (0 = off; ~1.0 for grain/detail);\n"
        "                     no effect at --trellis 0\n"
        "  -t, --trellis N    RDOQ placement (x264-compatible): 0 = off, 1 = final\n"   /* x264-ok */
        "                     macroblock only, 2 = every mode decision (default 1,\n"
        "                     or 0 at veryfast and below)\n");
    /* The denoisers' lines start a chunk of their own, for the same 4095-byte
     * reason as the other splits. */
    fprintf(stderr,
        "  --nr N             coefficient noise reduction, 0-2000 (default 0 = off):\n"
        "                     a per-position deadzone offset learned from the\n"
        "                     running coefficient energy; --nr-intra / --nr-inter\n"
        "                     set the two block classes separately (inter alone\n"
        "                     measured best). Pictures that read clean are skipped.\n"
        "  --mcstf            motion-compensated temporal pre-filter on the source\n"
        "                     (off by default); only noisy pictures are filtered.\n"
        "                     --mcstf-range N neighbours per side, 1-4 (default 1)\n"
        "  --tune NAME        grain, film, animation, psnr, ssim, zerolatency,\n"
        "                     stillimage, fastdecode\n"
        "  --direct MODE      B direct MV mode: auto (default: each B slice picks\n"
        "                     spatial or temporal by skippability; spatial at\n"
        "                     --subme 1), spatial, temporal\n"
        "  --me METHOD        motion search: dia, hex, umh (default: follow --preset;\n"
        "                     medium+faster = hex, slow+ = umh), esa (every whole-pel\n"
        "                     vector within --merange, by SAD) or tesa (the same,\n"
        "                     best candidates re-ranked by SATD). Both are slow.\n"
        "  --no-mixed-refs    one list-0 reference per P macroblock: its partitions\n"
        "                     search only the reference the 16x16 search chose\n"
        "  --no-chroma-me     accepted; the motion search here reads luma only\n");
    /* Third chunk, same 4095-byte reason as the split above. */
    fprintf(stderr,
        "  -m, --subme N      subpel/RD analysis level 1..11, x264's scale (default\n"   /* x264-ok */
        "                     from --preset; medium = 7). NOTE: with no --me, the\n"
        "                     search method follows it -- below 8 hex, 8 and above\n"
        "                     umh -- which x264 does not do. Pass --me to pin it.\n"   /* x264-ok */
        "                     N=0 is refused: x264's fastest, our 'unset' (= 10).\n"   /* x264-ok */
        "  -A, --partitions LIST  which partition shapes the mode decision may try,\n"
        "                     comma-separated: p8x8, p4x4, b8x8, i8x8, i4x4, plus\n"
        "                     none and all. Default follows --preset (medium =\n"
        "                     p8x8,b8x8,i8x8,i4x4; medium and faster drop p8x8 and\n"
        "                     b8x8 under rate control from a longer side of 1920;\n"
        "                     slow and above = all). p4x4 needs p8x8 and i8x8 needs\n"
        "                     --transform-8x8; either missing is an error, not a\n"
        "                     silent drop.\n"
        "  --p-part-gate N    refuse the P 16x8, 8x16 and 8x8 searches when the\n"
        "                     16x16 result already costs under N lambda and the\n"
        "                     neighbourhood is homogeneous (default 400, 0 = off,\n"
        "                     same as --no-p-part-gate). Inert at --subme 9+.\n"
        "  --lr-settle N      end the lookahead's lowres block search at its own\n"
        "                     predictor when that already leaves under N of SAD\n"
        "                     per lowres pixel (default from --preset: 1 at faster\n"
        "                     and below, else 0 = off; medium and fast under rate\n"
        "                     control take 2 from a longer side of 3840). Reaches\n"
        "                     both the lookahead's field and the mb-tree walk,\n"
        "                     but at --subme 4 and below no B frame's field,\n"
        "                     and none at --subme 1 without mb-tree.\n"
        "  --lr-subgate N     skip the lowres subpel refine when the whole-pel\n"
        "                     winner is under N of SATD per lowres pixel\n"
        "                     (default 0 = off). Reaches what --lr-settle does.\n"
        "  --b8-band N        decline the B_8x8 quadrant gate and its eight\n"
        "                     motion searches in a row band whose lookahead\n"
        "                     pair-leg cost field has a CoV^2 under N hundredths\n"
        "                     (default 0 = off, same as --no-b8-band).\n"
        "  --b-intra-band N   skip the B intra SATD screen and the intra trial\n"
        "                     in a row band whose lookahead intra cost is more\n"
        "                     than N/16 of its lookahead inter cost (default\n"
        "                     0 = off, same as --no-b-intra-band).\n"
        "  --mbt-depfloor N   refuse the mb-tree deposit where the block's own\n"
        "                     propagation fraction is under N/256 (default 0 =\n"
        "                     off, deposit everything).\n"
        "  --b-preme-skip N   end a B macroblock at skip before its motion search\n"
        "                     when the skip residual is already under the cheapest\n"
        "                     rate any coded mode could pay: 0 off, 1 non-reference\n"
        "                     B slices, 2 also reference B's a propagation guard\n"
        "                     admits, 3 and 4 the same two with the bound read as\n"
        "                     an absolute distortion. Default 0, but 2 at medium\n"
        "                     and faster under rate control from a longer side of\n"
        "                     1920. Inert at --subme 9+.\n"
        "  --rd-surv-rank N   RD at most N candidates per set in the B tournament,\n"
        "                     ranked by their screening cost (0 = off, the\n"
        "                     default: RD everything the score threshold admits).\n"
        "                     No effect at --subme 6 and below.\n"
        "  --subpel N         refinement PATTERN, no x264 equivalent: 0 square,\n"   /* x264-ok */
        "                     1 diamond, 2 capped diamond (default from --preset;\n"
        "                     medium = 2). Set by the preset separately from --subme.\n"
        "  --merange N        UMH, esa and tesa search radius in integer pels\n"
        "                     (default 16, x264's --merange). dia and hex ignore it.\n"   /* x264-ok */
        "  --qcomp F          rate-curve compression 0..1 (default 0.6, x264's\n"   /* x264-ok */
        "                     --qcomp). Sets the ABR curve and the mb-tree strength\n"
        "                     derived from it; the CRF and 2-pass curves carry their\n"
        "                     own and are NOT affected, unlike x264's.\n"   /* x264-ok */
        "  --deadzone-inter N / --deadzone-intra N   luma quantisation deadzone,\n"
        "                     0..32, x264's flags and x264's inversion (defaults 21\n"   /* x264-ok */
        "                     and 11). Passing either leaves the exact shipped\n"
        "                     expression for the 1/64 approximation of it, so even\n"
        "                     x264's defaults are not a no-op here, and it turns off\n"   /* x264-ok */
        "                     the NEON quant path.\n");
    /* Fourth chunk, same 4095-byte reason as the splits above. */
    fprintf(stderr,
        "  --aq-mode N        AQ form: 1 = log2-variance, 2 = adaptive gain\n"
        "                     (default; 1 under mb-tree's derived shape). N=0 is\n"
        "                     refused -- AQ off is --aq-strength 0 here.\n"
        "  --no-mbtree        skip mb-tree propagation entirely (x264's own policy\n"   /* x264-ok */
        "                     at constant QP, where it is already the default here)\n"
        "  --mbtree           run mb-tree at a preset that turns it off (superfast\n"
        "                     and ultrafast)\n"
        "  --no-dct-decimate  never drop a block of marginal coefficients\n"
        "  --no-fast-pskip    no cheap P_Skip pre-test; every P macroblock takes\n"
        "                     the full analysis path (slower, and it moves bits)\n"
        "  --no-psy           --psy-rd 0 --psy-trellis 0, as x264 spells it\n"   /* x264-ok */
        "  --no-asm           force every scalar C path (no NEON)\n"
        "  --ipratio F / --pbratio F   2-PASS ONLY: the I-to-P and P-to-B qscale\n"
        "                     factors of the offline allocator (x264's numbers and\n"   /* x264-ok */
        "                     defaults, 1.4 and 1.3). The single-pass modes\n"
        "                     carry their own I/P/B anchoring and do not read these.\n"
        "  --cplxblur F       2-PASS ONLY: the allocator's complexity blur\n"
        "                     (default 20; a gaussian of sigma F/2 frames).\n"
        "                     --qblur is accepted and ignored\n"
        "  --abr-model M      ABR allocation with neither mb-tree nor B frames\n"
        "                     (ultrafast, or --bframes 0 --rc-lookahead 0): default\n"
        "                     or rf. Elsewhere both use the rate-factor ledger.\n"
        "  (--subme/--subpel override the preset; --merange, --qcomp, --aq-mode,\n"
        "   --no-dct-decimate, --no-fast-pskip, --no-asm, the ratio pair,\n"
        "   --cplxblur and the deadzone pair reach the encoder through the Y264_*\n"
        "   variable they were promoted from, which still wins if it is set in the\n"
        "   environment.)\n"
        "  --cabac / --cavlc  entropy coder (default CABAC)\n"
        "  -r, --ref N        reference frames (default from --preset, medium = 3;\n"
        "                     2 at medium under rate control from a longer side\n"
        "                     of 3840)\n"
        "  -b, --bframes N    consecutive B frames (default 3; 0 at ultrafast)\n"
        "  --transform-8x8 / --no-transform-8x8   8x8 transform+intra (default on,\n"
        "                     High profile; --no- for Baseline/Main)\n"
        "  --cqm MODE         quant matrices: flat (default) or jvt (High profile)\n"
        "  --no-sei           suppress the settings SEI (emitted by default)\n");
    fprintf(stderr,
        "  --cqmfile FILE     custom quant matrices from a JM-format file\n"
        "                     (INTRA4X4_LUMA = w,w,...; raster order). Overrides\n"
        "                     every other --cqm* option. High profile.\n"
        "  --cqm4 L / --cqm8 L   every 4x4 (16 weights) or 8x8 (64 weights) list\n"
        "  --cqm4i L, --cqm4p L, --cqm8i L, --cqm8p L   the intra or inter lists\n"
        "  --cqm4iy L, --cqm4ic L, --cqm4py L, --cqm4pc L, --cqm8iy L, --cqm8py L\n"
        "                     one list each (y luma, c both chroma planes).\n"
        "                     L is comma-separated weights 1..255 in raster order,\n"
        "                     16 = flat; unnamed lists stay flat, and all-flat\n"
        "                     writes no matrix at all.\n");
    /* Fifth chunk, same 4095-byte reason as the splits above. */
    fprintf(stderr,
        "  -f, --deblock A:B  in-loop deblocking filter offsets, each -6..6, in the\n"
        "                     slice header's own div2 units (default -1:-1 when the\n"
        "                     longer side is 1280 or more, 0:0 below or with psy off)\n"
        "  --no-deblock       no in-loop deblocking at all\n"
        "  --b-pyramid MODE   none | normal (default). none codes a flat B run.\n"
        "                     strict is not implemented and is refused.\n"
        "  --no-weightb / --weightb   implicit weighted biprediction on B slices\n"
        "                     (on by default)\n"
        "  --weightp N        explicit weighted prediction on P slices: 0 off,\n"
        "                     1 one weight per reference from the frame's DC ratio\n"
        "                     (default), 2 the refined weight plus a duplicate\n"
        "                     reference slot, so the choice is per macroblock.\n"
        "                     2 needs --ref 2 or more and is refused with --tff/--bff.\n"
        "  --constrained-intra  intra prediction in P and B slices reads no\n"
        "                     inter-coded neighbour, so an intra macroblock decodes\n"
        "                     from intra data alone. Error resilience; costs bits.\n"
        "                     Off by default.\n"
        "  --chroma-qp-offset N   PPS chroma_qp_index_offset, -12..12 (default by the\n"
        "                     longer side: -4 below 1280, -2 below 1920, 0 from\n"
        "                     1920 up; 0 with psy off).\n"
        "                     Reaches the quantiser and the deblock chroma edge QP.\n"
        "  --qpmin N / --qpmax N  bounds on the coded QP the rate control may pick\n"
        "                     (defaults 0 and 51); --qpmax under 51 is refused\n"
        "                     with --nal-hrd\n"
        "  --qpstep N         largest QP move between consecutive frames of one\n"
        "                     type (default 4)\n"
        "  --vbv-init F       initial VBV occupancy: <=1 a fraction of\n"
        "                     --vbv-bufsize, above 1 kbit. Default full.\n"
        "  --crf-max Q        ceiling on the QP the VBV may raise a --crf frame\n"
        "                     to. Needs --crf and a VBV. The buffer is allowed to\n"
        "                     under-run rather than starve the frame: a quality\n"
        "                     floor, bought with the buffer model. Refused with\n"
        "                     --nal-hrd.\n"
        "  --ratetol F        how far ABR may drift from its target before the\n"
        "                     correction answers, as a fraction of the bitrate\n"
        "                     (default 1.0). Smaller tracks the rate closer and\n"
        "                     swings the quality more; inf takes the term out.\n"
        "  --mvrange N        vertical motion-vector range in luma samples. Default\n"
        "                     is the level's Table A-1 bound; only a value TIGHTER\n"
        "                     than the level's has any effect.\n"
        "  --sps-id N         seq_parameter_set_id, 0..31 (default 0)\n"
        "  --slices N         cut each picture into N independently decodable\n"
        "                     slices on macroblock-row boundaries (default 1).\n"
        "                     A decoder can resynchronise at any of them, and each\n"
        "                     is its own NAL. The in-loop filter is NOT cut: the\n"
        "                     picture is deblocked whole, so slice edges do not\n"
        "                     show. Costs bits, buys loss resilience and decoder\n"
        "                     parallelism; it is not a threading knob here.\n"
        "  --profile NAME     baseline | main | high | high10 | high422 | high444.\n"
        "                     A CONSTRAINT, not a label: a tool the PRESET chose is\n"
        "                     narrowed to fit, a tool you NAMED is refused, and a\n"
        "                     profile the content cannot fit is refused. Default is\n"
        "                     derived from the tools and the content.\n"
        "  (the flags below add signalling only, except --nal-hrd, which also\n"
        "  holds the buffer it declares.)\n");
    /* Sixth chunk, same 4095-byte reason as the splits above. */
    fprintf(stderr,
        "  --aud              an access unit delimiter opens every access unit\n"
        "  --pic-struct       VUI pic_struct_present_flag and a pic_timing SEI\n"
        "                     per picture: 0 for a frame, 1 a top field, 2 a bottom\n"
        "  --frame-packing N  frame_packing_arrangement_type 0..7: 0 checkerboard,\n"
        "                     1 column, 2 row, 3 side-by-side, 4 top-bottom,\n"
        "                     5 frame alternation, 6 2D, 7 tile\n"
        "  --cll MAX,AVG      content light level SEI, cd/m^2\n"
        "  --mastering-display G(x,y)B(x,y)R(x,y)WP(x,y)L(max,min)\n"
        "                     mastering display colour volume SEI. Chromaticity in\n"
        "                     0.00002 units, luminance in 0.0001 cd/m^2. G,B,R is\n"
        "                     the spec order, not the R,G,B you would write.\n"
        "  --alternative-transfer <code|name>   the transfer a display should\n"
        "                     prefer over the VUI's (the names --transfer takes)\n"
        "  --overscan undef|show|crop           VUI overscan_info\n"
        "  --videoformat component|pal|ntsc|secam|mac|undef   VUI video_format\n"
        "  --nal-hrd vbr|cbr  write the buffer model INTO the stream: hrd_parameters\n"
        "                     in the VUI, a buffering_period SEI at every IDR and a\n"
        "                     pic_timing SEI per picture, so a receiver can verify\n"
        "                     the buffer instead of trusting it. Needs --vbv-maxrate\n"
        "                     and --vbv-bufsize. vbr declares a schedule the channel\n"
        "                     may pause on; cbr one that never pauses, so each\n"
        "                     access unit is padded up to the rate with filler, and\n"
        "                     needs a buffer larger than one picture period of\n"
        "                     arrival. Either way each picture is re-coded up to\n"
        "                     the QP ceiling until it arrives in time, leaving room\n"
        "                     for the next key the lookahead shows. An inter picture\n"
        "                     at QP 51 skips what it can when it is still late, or\n"
        "                     when it would make the coming key late and costs over\n"
        "                     twice the per-picture arrival by itself; one that\n"
        "                     still cannot fit is counted in a warning at the end.\n"
        "                     Pass 1 of a two-pass is not held (send its stream\n"
        "                     to /dev/null). Runs one encoder; refused with\n"
        "                     --crf-max, --qpmax under 51, forced qpfile QPs,\n"
        "                     --zones q=, --cut-split, --shot-table, --shot-crf\n"
        "                     and --segment-out.\n");
    /* the --nal-hrd lines push this chunk past 4095 bytes too */
    fprintf(stderr,
        "  --filler / --no-filler   pad (or refuse to pad) access units to the\n"
        "                     constant rate. Only under --nal-hrd cbr, where it is\n"
        "                     already on; --no-filler there gives the cbr headers\n"
        "                     over an unpadded stream, whose buffer a conforming\n"
        "                     decoder may overflow. For measuring, not for shipping.\n"
        "  --stitchable       size the DECLARED DPB from the level rather than\n"
        "                     from --ref/--bframes, so two encodes at the same\n"
        "                     geometry carry the same SPS. It raises the declared\n"
        "                     level, and with it the MV range, so it does move bits.\n"
        "  --fake-interlaced  declare a sequence that may carry fields\n"
        "                     (frame_mbs_only_flag 0) while coding frames only\n"
        "  --tff / --bff      code each frame as two FIELD pictures, top field\n"
        "                     first or bottom field first (PAFF). 4:2:0 only;\n"
        "                     an interlaced Y4M (It/Ib) picks\n"
        "                     the order on its own unless one of these says\n"
        "                     otherwise. --no-interlaced codes fields as frames.\n"
        "  --sar W:H          sample aspect ratio (e.g. 16:11; default square/unspecified)\n"
        "  --level L          force H.264 level (e.g. 3.1 or 40; default = auto from res/fps/DPB)\n"
        "  --cut-split             pre-scan the input and put GOP boundaries on scene cuts (changes the stream).\n"
        "                          From a file the pre-scan is a pass of its own and the encode streams;\n"
        "                          a pipe is held in memory, up to the limit\n"
        "  --shot-crf              per-shot CRF offsets from the shot table (implies --cut-split)\n"
        "  --shot-table            print the shot table (per-shot costs) as JSON on stderr (implies --cut-split)\n"
        "  --scan-out FILE         with --cut-split/--shot-crf: also save the pre-scan's result to FILE\n"
        "  --scan-in FILE          with --cut-split/--shot-crf: use a saved pre-scan instead of running one;\n"
        "                          refused unless frame count, geometry, scan settings and content match\n");
    /* Seventh chunk, same 4095-byte reason. */
    fprintf(stderr,
        "  --plan FILE             zones, one per line: \"first last [idr] [qp+N|qp-N]\" (frames from 0, inclusive);\n"
        "                          idr forces a keyframe at first (and a GOP boundary), qp offsets every frame in range\n"
        "  --zones LIST            zones inline, x264's syntax: start,end,q=N or start,end,b=F, joined by '/'\n"   /* x264-ok */
        "                          (frames from 0, inclusive). q= codes the range at QP N as --qp would; b=\n"
        "                          multiplies the range's bitrate by F, as a QP offset of -6*log2(F) on what\n"
        "                          the rate control chose. Any other zone option is refused, and so is --plan\n"
        "                          alongside it\n"
        "  --qpfile FILE           per-frame forces, one line per frame: \"<frame> <type> <qp>\" (frames from 0).\n"
        "                          Type I or K = IDR (under --open-gop too), P = anchor, B or b = B frame,\n"
        "                          - = leave the type alone;\n"
        "                          QP is ABSOLUTE 0..51, or -1 to leave it to the rate control. i (a forced\n"
        "                          non-IDR I) is refused. Unlisted frames are free.\n"
        "  --gop-threads K         pin every GOP instance's frame threads to K (a shot then re-encodes byte-identically alone)\n"
        "  --lag-threads N         size the staircase motion clamp for at most N pool threads (0 = the pool's width);\n"
        "                          pictures that move far up or down can get a wider one\n"
        "  --segment-out PATTERN   also write each GOP to its own file, PATTERN with a %%d for the GOP index;\n"
        "                          refused where the encode runs one encoder (--nal-hrd,\n"
        "                          --keyint 1 with a VBV)\n"
        "  --frame-stats FILE      one JSON line per coded frame: frame, gop, type, idr, ref, qp, bytes, k,\n"
        "                          \"fields\" (each field's type and bytes) under field coding\n"
        "                          (--tff/--bff or an interlaced Y4M),\n"
        "                          and \"control\" on a frame where a live control event took effect\n"
        "  --control FILE          live control events, one per line: \"<frame> <kind> [name=value ...]\",\n"
        "                          kinds rate (bitrate= maxrate= bufsize=), crf (value=), qp (min= max=),\n"
        "                          key, zone (last= offset=); frames from 0, nondecreasing\n"
        "  --control-fd N          the same lines read live from descriptor N between frames; the frame\n"
        "                          may be \"next\" (the next frame handed in)\n"
        "  --control-out FILE      write every applied event as a replayable --control log;\n"
        "                          needs --control or --control-fd\n"
        "                          (all three run one encoder instance; docs/live-control.md)\n"
        "  --range full|limited   VUI colour range (the Y4M XCOLORRANGE tag sets it too)\n"
        "  --colorprim, --transfer, --colormatrix <code|name>  VUI colour description: an H.273\n"
        "                          code or its name as ffmpeg or the reference CLI spells it, e.g.\n"
        "                          --colorprim bt2020 --transfer smpte2084|arib-std-b67 --colormatrix bt2020nc\n"
        "  --chromaloc 0..5        VUI chroma sample location\n"
        "  --output-depth N   code at 8 or 10 bits (default: the input's). 10 on\n"
        "                     8-bit input upshifts every sample by 2 and codes\n"
        "                     High 10; 8 on 10-bit input is refused, since that\n"
        "                     is a conversion and ffmpeg owns those.\n"
        "  --dump-recon PATH  write the encoder's reconstruction as Y4M\n"
        "  --version          print version and exit\n"
        "  -h, --help         print this list (--longhelp and --fullhelp print it too)\n");
}

static int read_line(FILE *f, char *buf, int cap);
static void hdr_fail_report(int len, long frame, int cap);
static void clean_hold(void);
static void clean_release(void);

/* Collect per-frame reconstructions in display order for --dump-recon. B-frames
 * reorder coding vs display, so one encode emits several frames out of order;
 * the callback stashes each by its display index and we write them in order. */
struct recon_dump {
    int w, h;
    uint8_t **frames;           /* frames[disp] = tight YUV, or NULL */
    int cap, count;
};
static void recon_dump_cb(void *ud, const yah264_picture_t *rec, int disp, int depth)
{
    struct recon_dump *rd = ud;
    if (disp >= rd->cap) {
        int nc = rd->cap ? rd->cap : 16;
        while (nc <= disp) nc *= 2;
        rd->frames = xrealloc(rd->frames, (size_t)nc * sizeof(uint8_t *));
        for (int i = rd->cap; i < nc; i++) rd->frames[i] = NULL;
        rd->cap = nc;
    }
    size_t ys = (size_t)rd->w * rd->h, cs = (size_t)(rd->w / g_sub_w) * (rd->h / g_sub_h);
    /* The library that produced this recon names its own sample width, so a
     * dumper registered once serves either encoder. */
    size_t sz = depth > 8 ? 2 : 1;
    uint8_t *buf = xmalloc((ys + 2 * cs) * sz), *dst = buf;
    for (int p = 0; p < 3; p++) {
        int pw = p ? rd->w / g_sub_w : rd->w, ph = p ? rd->h / g_sub_h : rd->h;
        const uint8_t *src = rec->plane[p];
        for (int y = 0; y < ph; y++) {
            memcpy(dst, src + (size_t)y * (size_t)rec->stride[p] * sz,
                   (size_t)pw * sz);
            dst += (size_t)pw * sz;
        }
    }
    free(rd->frames[disp]);
    rd->frames[disp] = buf;
    if (disp + 1 > rd->count) rd->count = disp + 1;
}

/* --- GOP-parallel multithreaded encoding ---
 *
 * Each GOP (an IDR followed by keyint-1 P frames) is independent, so it can be
 * encoded on its own core by its own encoder instance, and GOP outputs are
 * written in order.
 *
 * A GOP's bytes do not depend on WHICH thread encodes it. They CAN depend on
 * how many: --threads sets the per-worker frame-thread share k, and k=1 vs
 * k>=2 take different in-frame paths. Thread-count invariance is NOT offered
 * here (docs/plan.md); the reference encoder's output also varies with
 * thread count. What holds is
 * that the same input,
 * config AND thread count always give the same output -- anything else would
 * be a race. */

typedef struct fs_block {               /* frames follow, from byte 64 */
    struct fs_block *next;
    int live;
    size_t n_fresh; uint8_t *fresh;     /* frames never used */
    void *spare;                        /* retired frames, each pointing to the next */
} fs_block_t;
_Static_assert(sizeof(fs_block_t) <= 64, "frames start at byte 64");
typedef struct { uint8_t *y, *u, *v; fs_block_t *blk; } frame_t;

/* --- the streaming frame window ------------------------------------------
 *
 * Reading the input whole before a worker starts makes the resident set the
 * whole decoded clip -- 501 GiB for a two-hour 1080p title, and a measured
 * 447 MB against the reference encoder's 158 MB on 180 frames of samsung_720p. What a
 * worker set can actually see at one moment is g GOPs of at most keyint frames,
 * so the window the path needs is g * keyint plus the read-ahead that keeps the
 * next worker fed. Frames past that are retired: a GOP's frames are dead once
 * its worker publishes, which needs no per-frame refcount.
 *
 * Slots live in fixed segments, never in one realloc'd array: the reader grows
 * the store while workers index it, and a realloc would move the array out from
 * under a worker mid-GOP. A segment is 512 slots (16 KiB of pointers), and the
 * segment table is allocated once -- 33.5M frames, 387 hours at 24 fps. The
 * pixel buffers live in blocks, reused or freed as frames retire; the segments
 * are kept, because at 16 KiB each even a two-hour title's worth is 6 MB. */
#define FS_SEG_SH  9
#define FS_SEG_N   (1 << FS_SEG_SH)
#define FS_SEG_MAX 65536
/* frames are carved from blocks of about this size */
#ifdef Y264_HUGE_ASAN
#define FS_BLOCK   ((size_t)0)          /* one frame each, freed at once, so a late read is reported */
#else
#define FS_BLOCK   ((size_t)32 << 20)
#endif

typedef struct {
    const yah264_param_t *param;
    int keyint, width, height;
    int tp_grid;                        /* two-pass segments: keyframes inside at multiples of this */
    int tp_vbv;                         /* the split counts a VBV (tp_split_vbv) */
    unsigned char *tp_keys;             /* ...or at these frames, a scan's key map */
    /* Chroma geometry of the frames above, from the Y4M C tag. The store
 * carries it rather than assuming 4:2:0 -- that assumption was the one
 * thing forcing non-4:2:0 input onto the serial encoder. */
    int csp, sub_w, sub_h;
    uint8_t **gop_data;
    size_t   *gop_size;
    /* gop_start[g] is the first frame of GOP g, gop_start[n_gops] is n_frames.
 * Arithmetic by default (g*keyint); cut-aware
 * under --cut-split. Worker slicing reads only this, so the two paths
 * differ in the array's contents and nowhere else. */
    int *gop_start;
    int n_gops;
    int next_gop;
    pthread_mutex_t lock;
    /* Non-NULL = static assignment: gop_owner[i] names the worker that codes
 * GOP i, and wparam[w] carries that worker's own frame_threads share. */
    const yah264_param_t *wparam;
    int *gop_owner;
    /* Pull-queue case (more GOPs than workers). gop_order[] is the order the
 * queue hands GOPs out in -- longest first -- and gop_k[i] is GOP i's own
 * wavefront share, since the worker opens a fresh encoder per GOP and a
 * 250-frame GOP and a 25-frame one do not want the same width. Both NULL
 * selects the flat pull queue in GOP order. */
    const int *gop_order;
    const int *gop_k;
    /* Early dispatch (pipe only, above one thread): the workers start at frame 0 instead of
 * after EOF or the (threads+1)'th GOP, and the GOP handed out i-th opens
 * with max(early_kmin (3), ceil(early_t / (i + 1))) frame threads, capped at the
 * budget and at the wavefront's knee. A function of the hand-out index alone, so it does not
 * depend on how far the reader got. early_t = 0 is off. */
    int early_t, early_kmin, early_cap, early_conc;
    int early_n;                    /* GOP count from --frames, 0 = unknown */
    /* gop_k (or the uniform share) and early_conc for a budget of lag_t, which
 * size each GOP's lag_threads. lag_t = 0 is off. */
    int lag_t, lag_uniform, lag_conc;
    const int *lag_k;
    /* A streamed keyint split (no frame count, no cut split, no per-GOP plan
 * or rate carry): GOP g starts at g * keyint, so a worker may start it as
 * soon as that frame has been read instead of waiting for the GOP's last
 * frame to publish the boundary; the frame loop's end-of-input handling
 * trims a GOP that turns out short. */
    int stream_start;
    double *gop_rf;               /* per-GOP CRF from the shot plan (--shot-crf), or NULL */
    char   **gop_fst;             /* --frame-stats: each GOP's JSON lines (published with gop_data) */
    int      want_fst;            /* --frame-stats was asked for, so gop_fst is grown with the table */
    /* 2-pass. Every worker is its own encoder, so both halves of the stats
 * round-trip are split along the GOP boundaries: in pass 1 each GOP writes
 * its own file (they cannot share one -- they would truncate each other),
 * and in pass 2 each GOP reads back only its own records. gop_stats[g] is
 * that per-GOP path, NULL for a GOP with no stats. gop_target[g] is the
 * pass-2 budget in bits; 0 leaves the encoder to derive it. */
    char **gop_stats;
    const double *gop_target;

    /* --- streaming state, all of it under `lock` ---
 *
 * seg[i >> FS_SEG_SH][i & (FS_SEG_N-1)] is frame i. n_read is how many
 * frames the reader has published; live is how many are allocated and not
 * yet retired, and the reader blocks while live >= window. gops_final says
 * the GOP table has stopped growing, which is true from the start whenever
 * the frame count was known up front. */
    frame_t **seg;
    fs_block_t *blocks;             /* the memory all frames live in, oldest first */
    size_t n_blocks, block_frames;
    int n_read, live, window;
    /* Workers currently blocked on a frame the reader has not published. The
 * reader ignores the window while this is non-zero, which is what makes the
 * window a READ-AHEAD budget rather than a correctness bound: whatever it is
 * set to, a starving worker always gets its frame. */
    int waiting;
    /* The ceiling a starving worker cannot push the store past (frames). The
 * valve above lets the reader run ahead for as long as any worker waits, and
 * with every GOP worker waiting on its own first frame that ran the store to
 * thousands of full-resolution frames. INT_MAX = no ceiling. */
    int store_cap;
    /* Set while the main thread waits, before any worker exists, for the
 * split to be decidable: the reader then runs past the window and the
 * store ceiling, since nothing else could drain them. */
    int predispatch;
    /* The seek reader (a file whose frame count and GOP table are known up
 * front): frames are read in the order the workers consume them, each
 * in-flight GOP kept at most `readahead` frames ahead of its worker, rather
 * than in display order. An in-order reader has to hold every frame between
 * the oldest GOP still coding and the newest one starting, about half a
 * GOP per worker, and more whenever a worker starts a GOP far ahead of the
 * read head; this one holds (GOPs in flight + 1) x readahead whatever the
 * read speed and the title length. n_read is then the highest frame read
 * plus one, a bound for teardown and not a frontier, and a frame is ready
 * when its slot holds pixels. gop_rd[g] is GOP g's next frame to read and
 * gop_cons[g] the next one its worker will take. */
    int seek_rd, readahead;
    int *gop_rd, *gop_cons;
    /* wait_at[w]: the frame worker w is blocked on, -1 when it isn't. Only
     * the seek reader keeps it, for its stall check (seek_stalled) */
    int *wait_at;
    /* bumped when the schedule is published: the seek reader starts on
     * display order, and its cursor indexes whichever order is current */
    int order_gen;
    int lost;                       /* a GOP's frames were never read: fail */
    /* run[g]: one-frame GOPs straight before GOP g, filled in order as
     * workers ask, so the idr_pic_id base costs O(1) per GOP */
    int *idr_run, idr_run_n, idr_run_cap;
    size_t held;                    /* published-but-unwritten output bytes */
    int eof, rerr, abort_;
    int gops_final, gops_cap;
    unsigned char *gop_done;
    /* ABR carry (Y264_RC_CARRY, default on): each GOP imports the controller
 * state exported by the GOP handed out W places before it (W = workers),
 * which is always complete by then, so the chain is a function of the
 * hand-out order alone and the bits stay run-to-run deterministic for a
 * given thread count. rc_state[g] / rc_ready[g] are per GOP; pull_gop[k]
 * is the k-th GOP handed out (pull-queue mode). */
    int nworkers;
    /* ABR with more than one worker: one rate factor for every GOP in flight
 * (yah264_encoder_rc_share). NULL = each GOP chains through the carry. */
    yah264_rc_shared_t *rc_shared;
    yah264_rc_state_t *rc_state;
    unsigned char *rc_ready;
    int *pull_gop;
    pthread_cond_t cv_space;        /* reader waits: a GOP retired */
    pthread_cond_t cv_ready;        /* workers wait: frames or GOPs arrived */
    pthread_cond_t cv_emit;         /* writer waits: the next GOP published */
    /* a VBV pass 2's buffer, walked over the stream as written */
    int vw_on;
    double vw_size, vw_rate, vw_fill, vw_au;
    int vw_vcl;                         /* the open access unit has a slice */
    long vw_under;
} gop_job_t;

typedef struct { gop_job_t *j; int wid; } gop_arg_t;

/* Frames of read-ahead the window carries per in-flight GOP. It is read-ahead
 * and nothing else -- a worker retires each frame as it feeds it -- so the
 * figure answers "how far ahead of a consumer should the reader be allowed to
 * run", not "how much does a worker hold". 16 covers a page-cache read (0.3 ms
 * at 720p) against a frame's encode (tens of ms) with two orders to spare, and
 * the starvation valve means an underestimate costs latency, never progress. */
#define STREAM_READAHEAD 16L

/* input frames resident at once, at worst */
static long window_hold(long need, int nthreads, long store_cap, int seek)
{
    long hold = store_cap < need ? store_cap : need;
    long ahead = (long)(nthreads + 2) * STREAM_READAHEAD;
    return seek && ahead < hold ? ahead : hold;
}

/* The early share's floor. 3, not 2: it lifts the late GOPs' share from 2 to
 * 3, and on the three 1080p segments that bought 0.98-1.03x the reference
 * encoder's wall against 1.04-1.10x at 2, with BD-rate (VMAF-NEG) equal
 * within 0.04% (2026-09-27). */
#define EARLY_KMIN 3

/* Frame i's slot, allocating its segment on first touch. Caller holds the lock
 * whenever this can allocate (the reader); a worker only ever reads a slot the
 * reader published before releasing the lock, so the mutex carries the
 * ordering and the pixel pointers need no atomics of their own. */
static frame_t *fs_slot(gop_job_t *j, int i)
{
    int s = i >> FS_SEG_SH;
    if (!j->seg[s]) j->seg[s] = calloc(FS_SEG_N, sizeof(frame_t));
    return j->seg[s] ? &j->seg[s][i & (FS_SEG_N - 1)] : NULL;
}

/* free empty blocks, but keep room for the window while frames are still read */
static void fs_trim(gop_job_t *j)
{
    for (fs_block_t **p = &j->blocks, *b; (b = *p); ) {
        if (b->live || (FS_BLOCK && !j->eof && (j->n_blocks - 1) * j->block_frames < (size_t)j->window)) {
            p = &b->next;
            continue;
        }
        *p = b->next;
        j->n_blocks--;
        y264_huge_free(b);
    }
}

/* Retire a frame its worker has encoded. Under the lock, so the count the
 * reader blocks on moves with the free. */
static void fs_retire(gop_job_t *j, int i)
{
    frame_t *f = &j->seg[i >> FS_SEG_SH][i & (FS_SEG_N - 1)];
    if (FS_BLOCK) {
        *(void **)(void *)f->y = f->blk->spare;
        f->blk->spare = f->y;
    }
    if (!--f->blk->live) fs_trim(j);
    f->y = f->u = f->v = NULL;
    j->live--;
}

/* from the oldest block with room, so newer ones empty; every call has the same sizes */
static int frame_new(gop_job_t *j, frame_t *f, size_t ys, size_t cs)
{
    size_t sz = y264_huge_part(ys) + 2 * y264_huge_part(cs);
    uint8_t *m;
    pthread_mutex_lock(&j->lock);
    fs_block_t **p = &j->blocks, *b;
    while ((b = *p) && !b->spare && !b->n_fresh) p = &b->next;
    if (!b) {
        size_t n = FS_BLOCK > sz + 64 ? (FS_BLOCK - 64) / sz : 1;
        b = y264_huge_malloc(64 + n * sz);
        if (!b) { pthread_mutex_unlock(&j->lock); return -1; }
        *b = (fs_block_t){ .n_fresh = n, .fresh = (uint8_t *)b + 64 };
        *p = b;
        j->n_blocks++;
        j->block_frames = n;
    }
    if (b->spare) {
        m = b->spare;
        b->spare = *(void **)b->spare;
    } else {
        m = b->fresh;
        b->fresh += sz;
        b->n_fresh--;
    }
    b->live++;
    pthread_mutex_unlock(&j->lock);
    f->blk = b;
    f->y = y264_huge_carve(&m, ys);
    f->u = y264_huge_carve(&m, cs);
    f->v = y264_huge_carve(&m, cs);
    return 0;
}

static void fs_free(gop_job_t *j)
{
    for (fs_block_t *b; (b = j->blocks); ) { j->blocks = b->next; y264_huge_free(b); }
    for (int s = 0; s < FS_SEG_MAX; s++) free(j->seg[s]);
    free(j->seg);
}

/* Frame i has been read and not yet taken. Under the lock. */
static int fs_ready(const gop_job_t *j, int i)
{
    if (!j->seek_rd) return i < j->n_read;
    const frame_t *s = j->seg[i >> FS_SEG_SH];
    return s && s[i & (FS_SEG_N - 1)].y != NULL;
}

/* Append a GOP boundary and grow the per-GOP output arrays with it. Only the
 * unknown-frame-count path calls this; when n is known the table is built whole
 * before the reader starts. Under the lock. */
static void gop_grow(gop_job_t *j);
static void gop_push(gop_job_t *j, int end)
{
    if (j->n_gops + 2 > j->gops_cap) gop_grow(j);
    j->gop_start[++j->n_gops] = end;
}

/* Grow the per-GOP arrays by one step (64, then doubling). Under the lock,
 * or before the workers exist. */
static void gop_grow(gop_job_t *j)
{
    {
        int nc = j->gops_cap ? j->gops_cap * 2 : 64;
        int *gs = xrealloc(j->gop_start, (size_t)(nc + 1) * sizeof(int));
        uint8_t **gd = xrealloc(j->gop_data, (size_t)nc * sizeof(uint8_t *));
        size_t *gz = xrealloc(j->gop_size, (size_t)nc * sizeof(size_t));
        unsigned char *gk = xrealloc(j->gop_done, (size_t)nc);
        yah264_rc_state_t *rs = xrealloc(j->rc_state, (size_t)nc * sizeof(*rs));
        unsigned char *rr = xrealloc(j->rc_ready, (size_t)nc);
        int *pg = xrealloc(j->pull_gop, (size_t)nc * sizeof(int));
        /* Grown with the rest rather than beside it: --frame-stats reached this
 * path with its array never allocated, because the array is built only
 * where the whole-input scan builds the GOP table. The symptom was an
 * empty stats file and no diagnostic. */
        char **gf = j->want_fst ? xrealloc(j->gop_fst, (size_t)nc * sizeof(char *)) : NULL;
        j->gop_start = gs; j->gop_data = gd; j->gop_size = gz; j->gop_done = gk;
        if (gf) j->gop_fst = gf;
        j->rc_state = rs; j->rc_ready = rr; j->pull_gop = pg;
        for (int i = j->gops_cap; i < nc; i++) {
            j->gop_data[i] = NULL; j->gop_size[i] = 0; j->gop_done[i] = 0;
            if (j->gop_fst) j->gop_fst[i] = NULL;
            memset(&j->rc_state[i], 0, sizeof j->rc_state[i]); j->rc_ready[i] = 0; j->pull_gop[i] = -1;
        }
        j->gops_cap = nc;
    }
}

/* Longest GOP first, index breaking ties -- a total order, so the queue hands
 * work out in the same sequence on every run and at every thread count. */
typedef struct { int len, idx; } gop_len_t;

static int gop_len_cmp(const void *a, const void *b)
{
    const gop_len_t *x = a, *y = b;
    if (x->len != y->len) return x->len < y->len ? 1 : -1;
    return x->idx - y->idx;
}

static void buf_append(uint8_t **buf, size_t *sz, size_t *cap,
                       const uint8_t *data, size_t n)
{
    if (*sz + n > *cap) {
        while (*sz + n > *cap) *cap *= 2;
        *buf = xrealloc(*buf, *cap);
    }
    memcpy(*buf + *sz, data, n);
    *sz += n;
}

/* Y264_RC_CARRY=0 disables the cross-GOP ABR carry (each GOP re-solves its
 * own rate problem from the seeds, the pre-2026-09-02 behaviour). */
static int rc_carry_on(void)
{
    static int v = -1;
    if (v < 0) { const char *s = y264_env("Y264_RC_CARRY"); v = s ? (atoi(s) ? 1 : 0) : 1; }
    return v;
}

/* The carry arrays for a GOP count known up front (the growth path in
 * gop_push handles the streamed case). */
static void job_rc_alloc(gop_job_t *j, int n)
{
    j->rc_state = xcalloc((size_t)n, sizeof(*j->rc_state));
    j->rc_ready = xcalloc((size_t)n, 1);
    j->pull_gop = xmalloc((size_t)n * sizeof(int));
    for (int i = 0; i < n; i++) j->pull_gop[i] = -1;
}
/* Both allocators' release (job_rc_alloc above, the growth path in gop_push).
 * Every exit of encode_threaded that frees gop_start calls it. */
static void job_rc_free(gop_job_t *j)
{
    free(j->rc_state); free(j->rc_ready); free(j->pull_gop); free(j->tp_keys);
    j->rc_state = NULL; j->rc_ready = NULL; j->pull_gop = NULL; j->tp_keys = NULL;
}


/* Name the calling thread so a profile attributes by role (E4: unnamed
 * threads made the per-thread counter split useless). Best effort, no
 * error path: a name is a diagnostic, never a dependency. */
static void y264_thread_name(const char *name)
{
#if defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), name);
#else
    (void)name;
#endif
}

/* Under early dispatch, the frame threads of the GOP handed out k-th from a
 * budget of t. */
static int early_share(int t, int kmin, int conc, int cap, int k, int edge)
{
    int ek = (t + k) / (k + 1);
    if (ek < kmin) ek = kmin;
    if (conc > 0) {                     /* the store runs this many GOPs at once */
        int kc = (t + conc - 1) / conc;
        if (ek < kc) ek = kc;
    }
    if (edge)
        ek = t;
    if (ek > t) ek = t;
    return ek < cap ? ek : cap;
}

/* How many GOPs early dispatch shares the budget over, 0 = all g. A store
 * ceiling below g GOPs of input bounds how many GOPs can be coding at once, and
 * so does the memory budget's worker count: shared over g, the later GOPs
 * would start on the floor share and the machine would idle. */
static int early_conc_for(int store_cap, int keyint, int g, int mem_g)
{
    int conc = 0;
    if (store_cap < INT_MAX && keyint > 0) {
        int c = store_cap / keyint;
        if (c < 1) c = 1;
        if (c < g) conc = c;
    }
    if (mem_g && (!conc || conc > mem_g)) conc = mem_g;
    return conc;
}

static void *gop_worker(void *arg)
{
    gop_arg_t *a = arg;
    { char nm[24]; snprintf(nm, sizeof nm, "y264-gop%d", a->wid); y264_thread_name(nm); }
    gop_job_t *j = a->j;
    int W = j->width;                   /* the INPUT frame width; the coded one is p.width */
    int scan = 0;
    for (;;) {
        int g, start, end, idr_base = 0;
        double tpull = g_gop_trace ? gop_trace_now() : 0;
        pthread_mutex_lock(&j->lock);
        int k = -1;                             /* pull index (pull-queue mode) */
        if (j->gop_owner) {                     /* static: walk my own GOPs */
            while (scan < j->n_gops && j->gop_owner[scan] != a->wid) scan++;
            g = scan++;
        } else {
            k = j->next_gop++;
            g = k;
            if (g < j->n_gops && j->gop_order)
                g = j->gop_order[g];
            if (g < j->n_gops && j->pull_gop) j->pull_gop[k] = g;
        }
        /* Wait for the GOP to exist. It may not yet: a streamed input with no
 * length to read the count off publishes boundaries as it reads them,
 * so "past the end" and "not read yet" are the same index until EOF
 * settles it. The window is NOT g complete GOPs once the split narrows it
 * to (g + 1) x readahead frames, so a worker that has retired its last GOP
 * can be waiting on a boundary a whole keyint beyond a full window. It
 * counts as starved, which lets the reader past the window the same way
 * the per-frame wait below does; without that a pipe longer than
 * (threads + 1) x keyint deadlocks the reader against the worker. */
        int early_gop = 0;
        while (!j->abort_ && g >= j->n_gops && !j->gops_final) {
            if (j->stream_start && k >= 0 && k < j->gops_cap &&
                j->n_read > (long)g * j->keyint) { early_gop = 1; break; }
            j->waiting++;
            pthread_cond_broadcast(&j->cv_space);
            pthread_cond_wait(&j->cv_ready, &j->lock);
            j->waiting--;
        }
        if (early_gop) {
            /* Every boundary of this split is a multiple of keyint, so the
 * start is exact; the end is the most the GOP can hold, and the frame
 * loop stops at end of input. */
            start = g * j->keyint;
            end   = start + j->keyint;
            /* Record the pull here too. Without it the GOP pulled W places
 * later finds no predecessor and opens its rate control cold: on a piped
 * input every GOP a worker reached before the reader had published its
 * boundary restarted the ABR ledger, the VBV occupancy and the opening
 * fit (at one thread, nine GOPs of twelve on a 3000-frame pipe). */
            if (j->pull_gop) j->pull_gop[k] = g;
            idr_base = j->keyint == 1 ? g & 1 : 0;
        } else {
            if (j->abort_ || g >= j->n_gops) { pthread_mutex_unlock(&j->lock); break; }
            start = j->gop_start[g];
            end   = j->gop_start[g + 1];
            /* a one-frame GOP ends on its IDR, so the next GOP's IDR must
             * take the other id: alternate along a run of them */
            if (g >= j->idr_run_cap) {
                int nc = j->idr_run_cap ? j->idr_run_cap : 64;
                while (nc <= g) nc *= 2;
                j->idr_run = xrealloc(j->idr_run, (size_t)nc * sizeof(int));
                j->idr_run_cap = nc;
            }
            for (; j->idr_run_n <= g; j->idr_run_n++) {
                int i = j->idr_run_n;
                j->idr_run[i] = i > 0 && j->gop_start[i] - j->gop_start[i - 1] == 1
                              ? j->idr_run[i - 1] + 1 : 0;
            }
            idr_base = j->idr_run[g] & 1;
            if (k >= 0 && j->pull_gop) j->pull_gop[k] = g;   /* a GOP waited for is a pull like any other */
        }
        /* Wait for the GOP's FIRST frame, not for all of it. Blocking until
 * the whole slice is resident is what would force the
 * window to hold g whole GOPs; a worker consumes in display order and the
 * encoder copies each frame into its own lookahead ring before
 * encoder_encode returns, so one frame at a time is all it ever needs.
 *
 * It counts as starved, like the waits either side of it. With the frame
 * count known the table is whole from the start, so the GOP-exists wait
 * above never runs and this is the only wait a worker's first frame meets,
 * while GOP starts are keyint frames apart and the window is only
 * (g + 1) x readahead. Without the valve the reader parked at the window
 * and a GOP could start only once the GOPs before it had consumed their way
 * down to it: 750 frames of 1080p by path at three threads started its
 * three GOPs at 0, 5.2 and 19.4 s. */
        while (!j->abort_ && !fs_ready(j, start) && !j->eof) {
            j->waiting++;
            if (j->wait_at) j->wait_at[a->wid] = start;
            pthread_cond_broadcast(&j->cv_space);
            pthread_cond_wait(&j->cv_ready, &j->lock);
            j->waiting--;
        }
        if (j->wait_at) j->wait_at[a->wid] = -1;
        if (j->abort_) { pthread_mutex_unlock(&j->lock); break; }
        /* input ended short. not under the seek reader, whose n_read is the
         * highest frame read and not a frontier: an unread GOP there is caught
         * in the frame loop below */
        if (end > j->n_read && j->eof && !j->seek_rd) end = j->n_read;
        pthread_mutex_unlock(&j->lock);
        if (end <= start) {                     /* nothing to code; still publish */
            pthread_mutex_lock(&j->lock);
            j->gop_done[g] = 1;
            if (j->rc_ready) j->rc_ready[g] = 1;   /* nothing exported; waiters move on */
            pthread_cond_broadcast(&j->cv_emit);
            pthread_mutex_unlock(&j->lock);
            continue;
        }

        yah264_param_t p = j->wparam ? j->wparam[a->wid] : *j->param;
        /* The split's state as of now, read once under the lock: the reader
 * thread publishes boundaries and the final count under it. */
        pthread_mutex_lock(&j->lock);
        int gops_final = j->gops_final, n_gops = j->n_gops;
        int bp_frames = g > 0 && p.nal_hrd ? j->gop_start[g] - j->gop_start[g - 1] : 0;
        pthread_mutex_unlock(&j->lock);
        /* Early dispatch: whether EOF has been read by now is pipe timing */
        if (j->early_t > 0) { gops_final = j->early_n > 0; n_gops = j->early_n; }
        if (j->gop_k)
            p.frame_threads = j->gop_k[g];
        int early_on = j->early_t > 0 && k >= 0;
        /* The edges run at full width. A GOP's frame threads are fixed
 * when its encoder opens, so a GOP that ends up running alone keeps
 * the share it was given while its siblings were alive: on a short
 * input (three 2160p GOPs) the second GOP ran its last 2.4 s on 8 of
 * 16 threads. The first three GOPs of a stream and, once the count is
 * final, the last two take the whole budget instead; the middle of a
 * long input keeps the shared form, where full width everywhere cost
 * 8-14% more CPU-s. */
        int edge = k < 3 || (gops_final && g >= n_gops - 2);
        if (early_on)
            p.frame_threads = early_share(j->early_t, j->early_kmin, j->early_conc,
                                          j->early_cap, k, edge);
        if (j->lag_t > 0) {
            p.lag_threads = early_on ? early_share(j->lag_t, j->early_kmin, j->lag_conc,
                                                   j->early_cap, k, edge)
                          : j->lag_k ? j->lag_k[g] : j->lag_uniform;
            /* the library caps the lag at the pool's width, and under 2 threads there is no pool */
            if (p.lag_threads < 2 || p.frame_threads < p.lag_threads)
                p.frame_threads = p.lag_threads;
        }
        if (g_gop_threads > 0) {
            p.frame_threads = g_gop_threads;  /* --gop-threads: pinned, so a shot re-encodes byte-identically */
            if (g_lag_ref > 0) p.lag_threads = 0;
        }
        if (j->gop_rf)
            p.rc.rf = j->gop_rf[g];           /* --shot-crf: this GOP's shot CRF */
        if (j->gop_stats) {
            p.rc.stats = j->gop_stats[g];
            p.rc.tp_target_bits = j->gop_target ? j->gop_target[g] : 0.0;
        }
        /* Every GOP but the first is preceded by another in the output, so its
 * VBV buffer does not start full -- it starts wherever its predecessor
 * left one, and the encoder assumes the handoff level rather than a
 * buffer it has already spent. GOP 0 says nothing because a decoder's
 * buffer really is full there. Static in the GOP split, so it does not
 * depend on which worker coded the GOP or on how many threads ran. */
        if (g > 0 && p.rc.vbv_maxrate > 0 && p.rc.vbv_bufsize > 0)
            p.rc.vbv_seg_join = 1;
        p.idr_pic_id_base = idr_base;
        /* The same handoff, asked of the HRD clock instead of the buffer. This
 * GOP opens a buffering period at its first picture, and that picture's
 * cpb_removal_delay counts ticks back to the PREVIOUS period, which is
 * the previous GOP's first picture -- two ticks per input frame between
 * them. Static in the GOP split, like the flag above, so it does not
 * depend on which worker coded which GOP. */
        if (g > 0 && p.nal_hrd)
            p.rc.hrd_bp_ticks = 2 * bp_frames;
        /* ...and tell the encoder that the count above is only meaningful if it
 * opens no buffering period of its own in between. Assume segmented
 * unless the split is FINAL and holds exactly one GOP: a streamed input
 * publishes boundaries as it reads them, so "one so far" is not "one". */
        if (p.nal_hrd)
            p.rc.hrd_segmented = (gops_final && n_gops == 1) ? 0 : 1;
        int capped_crf = p.rc.method == YAH264_RC_CRF && p.rc.vbv_maxrate > 0 && p.rc.vbv_bufsize > 0;
        /* ABR carry: the predecessor is the GOP handed out W places earlier
 * (pull mode: pull index k - W; static mode: this worker's previous
 * GOP). Wait for its export, then credit the GOPs between at target. A
 * capped CRF takes the buffer and the costs its plan measured, from the
 * GOP right before it. */
        yah264_rc_state_t carry;
        int carry_ahead = 0;
        memset(&carry, 0, sizeof carry);
        /* not into a pass 1: it records what each GOP costs, and a carried
         * ledger codes identical GOPs at QPs 10 apart (a still image at
         * 150/150/150 k30, three threads), where the cost law no longer
         * holds and pass 2 split its budget wrong (-0.8 dB) */
        if ((p.rc.bitrate > 0 || (capped_crf && j->nworkers == 1))
            && rc_carry_on() && j->rc_state && p.rc.pass != 1) {
            int pred = -1, ahead = 0;
            if (k >= 0) {
                if (k >= j->nworkers) {
                    pred = j->pull_gop[k - j->nworkers];
                    pthread_mutex_lock(&j->lock);
                    for (int i = k - j->nworkers + 1; i < k; i++) {
                        int gi = j->pull_gop[i];
                        /* a GOP pulled ahead of the reader has no published
 * end yet; on that path every boundary is a multiple of keyint */
                        if (gi >= 0) ahead += gi < j->n_gops ? j->gop_start[gi + 1] - j->gop_start[gi] : j->keyint;
                    }
                    pthread_mutex_unlock(&j->lock);
                }
            } else {
                for (int i = g - 1; i >= 0; i--)
                    if (j->gop_owner[i] == a->wid) { pred = i; break; }
                for (int i = pred + 1; i < g && pred >= 0; i++)
                    ahead += j->gop_start[i + 1] - j->gop_start[i];
            }
            if (pred >= 0) {
                pthread_mutex_lock(&j->lock);
                while (!j->abort_ && !j->rc_ready[pred])
                    pthread_cond_wait(&j->cv_emit, &j->lock);
                carry = j->rc_state[pred];
                pthread_mutex_unlock(&j->lock);
                carry_ahead = ahead;
            }
        }
        double tr0 = g_gop_trace ? gop_trace_now() : 0;
        double tc0 = 0, pc0 = 0, pi0 = 0;
        if (g_gop_trace) { tc0 = gop_trace_tcpu(); gop_trace_proc(&pc0, &pi0); }
        /* a pass 1 or 3 encoder makes its GOP's stats file as it opens */
        int makes = j->gop_stats && p.rc.pass != 2;
        if (makes) clean_hold();
        yah264_encoder_t *e = g_api->encoder_open(&p);
        if (makes) clean_release();
        if (e && carry.valid) g_api->rc_import(e, &carry, carry_ahead);
        if (e && j->rc_shared) g_api->rc_share(e, j->rc_shared);
        /* Capped ABR and CRF: the GOP after this one starts from the exact occupancy
 * this one exports when it is the next GOP the same single worker codes
 * (rc_import with nothing ahead). Any other successor starts from the
 * handoff assumption, so this GOP has to deliver it. Static in the split
 * and the worker count, like the carry itself. */
        if (e && (capped_crf || (p.rc.bitrate > 0 && p.rc.vbv_maxrate > 0 && p.rc.vbv_bufsize > 0))) {
            pthread_mutex_lock(&j->lock);
            /* early dispatch without --frames: whether a GOP is last races EOF */
            int last = j->gops_final && g == j->n_gops - 1;
            if (j->early_t > 0)
                last = j->early_n && g == j->early_n - 1;
            pthread_mutex_unlock(&j->lock);
            int exact_next = j->nworkers == 1 && rc_carry_on() && j->rc_state;
            if (!last && !exact_next)
                g_api->vbv_handoff(e, end - start);
        }
        apply_video_signal(e);
        if (e) apply_zones(e, start, end);
        if (e) apply_forces(e, start, end, j->tp_grid, j->tp_keys);
        FILE *fst = NULL; char *fst_buf = NULL; size_t fst_len = 0;
        yah264_frame_stats_t *st_by = NULL;
        struct fst_carry fcarry = { 0 };
        if (g_frame_stats && e) {
            fst = open_memstream(&fst_buf, &fst_len);
            if (!fst) die("out of memory");
            st_by = xcalloc((size_t)(end - start), sizeof *st_by);
        }
        size_t cap = 1 << 16, sz = 0;
        uint8_t *buf = xmalloc(cap);
        yah264_nal_t *nal;
        int cnt;

        if (g_api->encoder_headers(e, &nal, &cnt) == 0)
            for (int i = 0; i < cnt; i++)
                buf_append(&buf, &sz, &cap, nal[i].payload, nal[i].size);

        for (int i = start; i < end; i++) {
            /* Wait for this frame, then retire it as soon as the encoder has
 * taken it. yah264_encoder_encode pads the picture into the
 * lookahead ring slot (or into e->plane with the window off) before
 * it returns, so the frame is dead on return -- the same ownership
 * rule as a GOP-wide retire, applied at the granularity the
 * consumer actually works at. */
            pthread_mutex_lock(&j->lock);
            while (!j->abort_ && !fs_ready(j, i) && !j->eof) {
                j->waiting++;
                if (j->wait_at) j->wait_at[a->wid] = i;
                pthread_cond_broadcast(&j->cv_space);   /* the reader may be parked */
                pthread_cond_wait(&j->cv_ready, &j->lock);
                j->waiting--;
            }
            if (j->wait_at) j->wait_at[a->wid] = -1;
            int have = !j->abort_ && fs_ready(j, i) && i < end;
            /* the seek reader ends only once every GOP is read, and a short
             * read is an error there, so this frame was skipped: coding on
             * would drop the GOP's tail and still exit 0 */
            if (!have && !j->abort_ && j->seek_rd) {
                fprintf(stderr, "y264: internal error: input frame %ld of GOP %d was "
                        "never read; the output is incomplete\n", i + g_seek_frames, g);
                j->lost = 1; j->abort_ = 1;
                pthread_cond_broadcast(&j->cv_ready);
                pthread_cond_broadcast(&j->cv_emit);
                pthread_cond_broadcast(&j->cv_space);
            }
            pthread_mutex_unlock(&j->lock);
            if (!have) { end = i; break; }              /* aborted, or short input */

            const frame_t *f = &j->seg[i >> FS_SEG_SH][i & (FS_SEG_N - 1)];
            /* W/H are the INPUT frame; --crop-rect shows the encoder a window
 * into it at the same stride (see the serial path's copy). */
            yah264_picture_t pic;
            memset(&pic, 0, sizeof(pic));
            pic.csp = j->csp;
            /* The crop offset is in SAMPLES and the planes are void*, so the
 * pointer arithmetic is in BYTES and scales with the library's
 * sample size -- 2 at 10-bit. Strides stay in samples, which is
 * what yah264_picture_t documents them as. */
            pic.width = p.width; pic.height = p.height; pic.pts = i - start;
            int cstride = W / j->sub_w;
            size_t yoff = ((size_t)g_crop_t * W + g_crop_l) * (size_t)g_enc_sample_sz;
            size_t coff = ((size_t)(g_crop_t / j->sub_h) * cstride + g_crop_l / j->sub_w)
                        * (size_t)g_enc_sample_sz;
            pic.plane[0] = (uint8_t *)f->y + yoff; pic.stride[0] = W;
            pic.plane[1] = (uint8_t *)f->u + coff; pic.stride[1] = cstride;
            pic.plane[2] = (uint8_t *)f->v + coff; pic.stride[2] = cstride;
            if (g_api->encoder_encode(e, &nal, &cnt, &pic) >= 0) {
                for (int k = 0; k < cnt; k++)
                    buf_append(&buf, &sz, &cap, nal[k].payload, nal[k].size);
                if (fst) frame_stats_emit(fst, e, &fcarry, nal, cnt, st_by, end - start, start, g, p.frame_threads);
            } else if (g_nforces) {
                g_force_reject = 1;             /* the qpfile named something unplaceable */
                g_force_reject_base = start;
            } else {
                g_gop_encode_err = 1;
            }

            pthread_mutex_lock(&j->lock);
            fs_retire(j, i);
            if (j->gop_cons) j->gop_cons[g] = i + 1;
            pthread_cond_broadcast(&j->cv_space);
            pthread_mutex_unlock(&j->lock);
        }
        for (;;) {                              /* flush (window + B reorder) */
            int fb = g_api->encoder_encode(e, &nal, &cnt, NULL);
            /* a force the encoder can only refuse once the frames behind it
             * are coded surfaces here, in the flush, not in the feed above */
            if (fb < 0) {
                if (g_nforces) {
                    g_force_reject = 1;
                    g_force_reject_base = start;
                } else {
                    g_gop_encode_err = 1;
                }
                break;
            }
            if (fb == 0 && cnt == 0)
                break;
            for (int k = 0; k < cnt; k++)
                buf_append(&buf, &sz, &cap, nal[k].payload, nal[k].size);
            if (fst) frame_stats_emit(fst, e, &fcarry, nal, cnt, st_by, end - start, start, g, p.frame_threads);
        }
        if (fst) { fclose(fst); free(st_by); fst_carry_free(&fcarry); }
        yah264_rc_state_t st;
        st.size = (int)sizeof st;
        int have_st = g_api->rc_state(e, &st) == 0;
        g_api->encoder_close(e);
        if (g_gop_trace) {
            double pc1, pi1, tc1 = gop_trace_tcpu();
            gop_trace_proc(&pc1, &pi1);
            fprintf(stderr, "gop-trace gop %d worker %d k %d frames %d start %.3f end %.3f pulled %.3f"
                    " tcpu %.3f pcpu %.3f pinstr %.0f\n",
                    g, a->wid, p.frame_threads, end - start, tr0, gop_trace_now(), tpull,
                    tc1 - tc0, pc1 - pc0, pi1 - pi0);
        }
        /* Publish. Frames are retired one at a time as they are fed, so
 * there is nothing left of this GOP to free here. */
        pthread_mutex_lock(&j->lock);
        if (j->rc_state) { if (have_st) j->rc_state[g] = st; j->rc_ready[g] = 1; }
        j->gop_data[g] = buf;
        j->gop_size[g] = sz;
        if (j->gop_fst) j->gop_fst[g] = fst_buf; else free(fst_buf);
        j->gop_done[g] = 1;
        j->held += sz;
        pthread_cond_broadcast(&j->cv_space);
        pthread_cond_broadcast(&j->cv_emit);
        pthread_mutex_unlock(&j->lock);
    }
    /* A worker leaving may be the last one the writer was waiting on. */
    pthread_mutex_lock(&j->lock);
    pthread_cond_broadcast(&j->cv_emit);
    pthread_mutex_unlock(&j->lock);
    return NULL;
}

/* --- the reader thread ---------------------------------------------------
 *
 * Parses Y4M frames into the window and blocks when it is full. `stop_at` is
 * the frame count to read (0 = until EOF); `hdr_len` is the FRAME header length
 * the caller measured, or -1 if it did not, and a stream that changes it is an
 * error rather than a silent miscount -- the frame count was read off the file
 * length on the assumption that it does not change. */
typedef struct {
    gop_job_t *j;
    FILE *in;
    long stop_at;
    size_t ys, cs;              /* SAMPLES per plane, not bytes: the disk width
                                 * and the encoder's can differ (--output-depth). */
    int keyint, hdr_len, verify_eof;
    long max_hold;              /* frames a pipe under --cut-split may hold, 0 = no limit */
    off_t base;                 /* the seek reader: frame 0's FRAME header */
    uint64_t rec;               /* ...and one frame's header plus payload, on disk */
} reader_arg_t;

static void reader_fail(gop_job_t *j)
{
    pthread_mutex_lock(&j->lock);
    j->rerr = 1; j->abort_ = 1; j->eof = 1; j->gops_final = 1;
    pthread_cond_broadcast(&j->cv_ready);
    pthread_cond_broadcast(&j->cv_emit);
    pthread_cond_broadcast(&j->cv_space);
    pthread_mutex_unlock(&j->lock);
}

static void *y4m_reader(void *arg)
{
    y264_thread_name("y264-y4m");
    reader_arg_t *r = arg;
    gop_job_t *j = r->j;
    char line[512];
    int n = 0;

    for (;;) {
        if (r->stop_at > 0 && n >= r->stop_at) break;
        int len = 0;
        if (!g_raw_input) {
            len = read_line(r->in, line, sizeof(line));
            if (len == -1) break;                       /* EOF */
            if (len < 0) {                              /* cut off, or no newline */
                hdr_fail_report(len, n, sizeof line);
                reader_fail(j); return NULL;
            }
            if (strncmp(line, "FRAME", 5) != 0) {
                fprintf(stderr, "y264: expected FRAME header at frame %ld\n",
                        n + g_seek_frames);
                reader_fail(j); return NULL;
            }
        } else {
            /* Raw input has no per-frame header, so EOF is only visible by
 * trying to read: peek one byte and put it back. */
            int c = fgetc(r->in);
            if (c == EOF) break;
            ungetc(c, r->in);
        }
        if (r->max_hold > 0 && n >= r->max_hold) {
            fprintf(stderr, "y264: the cut-split pre-scan cannot read a pipe twice, so it "
                    "holds the input, and %d frame(s) reach the memory limit; encode "
                    "from a file\n", n);
            reader_fail(j); return NULL;
        }
        if (!g_raw_input && r->hdr_len >= 0 && len != r->hdr_len) {
            fprintf(stderr, "y264: frame %ld has a %d-byte FRAME header where "
                    "frame %ld had %d -- per-frame parameters make the frame count "
                    "unreadable from the file length\n", n + g_seek_frames, len,
                    g_seek_frames, r->hdr_len);
            reader_fail(j); return NULL;
        }
        pthread_mutex_lock(&j->lock);
        while (!j->abort_ && !j->predispatch && j->live >= j->window &&
               (!j->waiting || j->live >= (j->store_cap > j->window ? j->store_cap : j->window)))
            pthread_cond_wait(&j->cv_space, &j->lock);
        int stop = j->abort_;
        frame_t *slot = stop ? NULL : fs_slot(j, n);
        pthread_mutex_unlock(&j->lock);
        if (stop) break;
        if (!slot) { fprintf(stderr, "y264: out of memory at frame %ld\n", n + g_seek_frames);
                     reader_fail(j); return NULL; }

        frame_t f;
        if (frame_new(j, &f, r->ys * (size_t)g_enc_sample_sz, r->cs * (size_t)g_enc_sample_sz) != 0) {
            fprintf(stderr, "y264: out of memory at frame %ld\n", n + g_seek_frames);
            reader_fail(j); return NULL;
        }
        unsigned bad = 0;
        int rp = read_planes3(r->in, f.y, f.u, f.v, r->ys, r->cs, &bad);
        if (rp != RP_OK) {
            read_fail_report(rp, bad, n);
            reader_fail(j); return NULL;
        }

        pthread_mutex_lock(&j->lock);
        *slot = f;
        j->n_read = ++n;
        ++j->live;
        /* Without a known frame count the GOP table is built as the frames
 * arrive: a GOP becomes dispatchable exactly when its last frame is
 * read, which is also what keeps the queue running forward. */
        if (!j->gops_final && n % r->keyint == 0) gop_push(j, n);
        pthread_cond_broadcast(&j->cv_ready);
        pthread_mutex_unlock(&j->lock);
    }

    if (r->verify_eof) {
        int more = g_raw_input ? (fgetc(r->in) != EOF)
                               : (read_line(r->in, line, sizeof(line)) != -1);
        if (more) {
            fprintf(stderr, "y264: input has more frames than its length implied "
                    "(read through frame %ld)\n", n - 1 + g_seek_frames);
            reader_fail(j); return NULL;
        }
    }
    pthread_mutex_lock(&j->lock);
    if (g_gop_trace)
        fprintf(stderr, "gop-trace eof t %.3f frames %d held %zu\n", gop_trace_now(), n,
                j->n_blocks * j->block_frames);
    j->eof = 1;
    fs_trim(j);
    if (!j->gops_final) {
        if (n > (j->n_gops ? j->gop_start[j->n_gops] : 0)) gop_push(j, n);
        j->gops_final = 1;
    }
    pthread_cond_broadcast(&j->cv_ready);
    pthread_cond_broadcast(&j->cv_emit);
    pthread_mutex_unlock(&j->lock);
    return NULL;
}

/* The next frame the seek reader should read, as a GOP index, or -1 when every
 * candidate is already `readahead` frames ahead of its worker; -2 when every
 * frame has been read. Under the lock.
 *
 * The candidates are the GOPs handed out and not yet read to their end, plus
 * the next one the queue will hand out, so a worker that finishes a GOP finds
 * its next one already started. Under static assignment every GOP has its own
 * worker from the outset and all of them are candidates. The GOP with the
 * least read ahead of its worker goes first, so a starving worker is always
 * served next, and ties go to the GOP handed out first, which is the one the
 * writer is waiting on. */
static int seek_pick(gop_job_t *j, int *lo, int *gen)
{
    int n = j->n_gops;
    if (*gen != j->order_gen) { *gen = j->order_gen; *lo = 0; }
    while (*lo < n) {
        int g = j->gop_owner || !j->gop_order ? *lo : j->gop_order[*lo];
        if (j->gop_rd[g] < j->gop_start[g + 1]) break;
        (*lo)++;
    }
    if (*lo >= n) return -2;
    int lim = j->gop_owner ? n : (j->next_gop + 1 < n ? j->next_gop + 1 : n);
    int best = -1, blead = 0;
    for (int kk = *lo; kk < lim; kk++) {
        int g = j->gop_owner || !j->gop_order ? kk : j->gop_order[kk];
        if (j->gop_rd[g] >= j->gop_start[g + 1]) continue;
        int lead = j->gop_rd[g] - j->gop_cons[g];
        if (lead >= j->readahead) continue;
        if (best < 0 || lead < blead) { best = g; blead = lead; }
    }
    return best;
}

/* With nothing the seek reader may read, a worker waiting on a frame that
 * isn't there waits on a GOP that isn't a candidate (one would lead by 0 and
 * be picked), so nothing will ever wake it. Exact, not timed: under the lock. */
static int seek_stalled(const gop_job_t *j, int *frame)
{
    if (!j->wait_at) return 0;
    for (int w = 0; w < j->nworkers; w++) {
        int i = j->wait_at[w];
        if (i >= 0 && !fs_ready(j, i)) { *frame = i; return 1; }
    }
    return 0;
}

/* The reader for a file with a known length and GOP table: see seek_rd in
 * gop_job_t. Every frame is a fixed-size record at base + i * rec, so a frame
 * is one seek away and the order frames are read in costs nothing but the
 * seek. The frames themselves are the same bytes in any order, so the output
 * is the in-order reader's. */
static void *y4m_reader_seek(void *arg)
{
    y264_thread_name("y264-y4m");
    reader_arg_t *r = arg;
    gop_job_t *j = r->j;
    char line[512];
    int lo = 0, gen = 0;
    /* a fault for the stall check's test: treat this GOP as read whole
     * without reading it, as a reader that skipped it would */
    const char *skip_env = y264_env("Y264_DBG_SEEK_SKIP");
    int skip = skip_env ? atoi(skip_env) : -1;

    for (;;) {
        pthread_mutex_lock(&j->lock);
        int g, stuck = -1;
        while (!j->abort_ && (g = seek_pick(j, &lo, &gen)) == -1) {
            if (seek_stalled(j, &stuck)) break;
            pthread_cond_wait(&j->cv_space, &j->lock);
        }
        if (stuck >= 0) {
            pthread_mutex_unlock(&j->lock);
            fprintf(stderr, "y264: internal error: input frame %ld is waited on and the "
                    "reader will never read it; stopping instead of hanging\n",
                    stuck + g_seek_frames);
            reader_fail(j);
            return NULL;
        }
        if (j->abort_ || g < 0) { pthread_mutex_unlock(&j->lock); break; }
        if (g == skip) {
            j->gop_rd[g] = j->gop_start[g + 1];
            skip = -1;
            pthread_mutex_unlock(&j->lock);
            continue;
        }
        int i = j->gop_rd[g];
        frame_t *slot = fs_slot(j, i);
        pthread_mutex_unlock(&j->lock);
        if (!slot) { fprintf(stderr, "y264: out of memory at frame %ld\n", i + g_seek_frames);
                     reader_fail(j); return NULL; }

        if (fseeko(r->in, r->base + (off_t)((uint64_t)i * r->rec), SEEK_SET) != 0) {
            fprintf(stderr, "y264: cannot seek to frame %ld\n", i + g_seek_frames);
            reader_fail(j); return NULL;
        }
        if (!g_raw_input) {
            int len = read_line(r->in, line, sizeof(line));
            if (len != r->hdr_len || strncmp(line, "FRAME", 5) != 0) {
                fprintf(stderr, "y264: frame %ld has no %d-byte FRAME header where "
                        "the file length put one -- per-frame parameters make the "
                        "frame count unreadable from the file length\n", i + g_seek_frames,
                        r->hdr_len);
                reader_fail(j); return NULL;
            }
        }
        frame_t f;
        if (frame_new(j, &f, r->ys * (size_t)g_enc_sample_sz, r->cs * (size_t)g_enc_sample_sz) != 0) {
            fprintf(stderr, "y264: out of memory at frame %ld\n", i + g_seek_frames);
            reader_fail(j); return NULL;
        }
        unsigned bad = 0;
        int rp = read_planes3(r->in, f.y, f.u, f.v, r->ys, r->cs, &bad);
        if (rp != RP_OK) {
            read_fail_report(rp, bad, i);
            reader_fail(j); return NULL;
        }
        pthread_mutex_lock(&j->lock);
        *slot = f;
        j->gop_rd[g] = i + 1;
        if (i + 1 > j->n_read) j->n_read = i + 1;
        ++j->live;
        pthread_cond_broadcast(&j->cv_ready);
        pthread_mutex_unlock(&j->lock);
    }

    pthread_mutex_lock(&j->lock);
    int aborted = j->abort_;
    pthread_mutex_unlock(&j->lock);
    if (!aborted && r->verify_eof) {
        int more = fseeko(r->in, r->base + (off_t)((uint64_t)r->stop_at * r->rec), SEEK_SET) != 0 ||
                   (g_raw_input ? (fgetc(r->in) != EOF)
                                : (read_line(r->in, line, sizeof(line)) != -1));
        if (more) {
            fprintf(stderr, "y264: input has more frames than its length implied "
                    "(read through frame %ld)\n", r->stop_at - 1 + g_seek_frames);
            reader_fail(j); return NULL;
        }
    }
    if (g_gop_trace)
        fprintf(stderr, "gop-trace eof t %.3f frames %ld\n", gop_trace_now(), r->stop_at);
    pthread_mutex_lock(&j->lock);
    j->eof = 1;
    fs_trim(j);
    pthread_cond_broadcast(&j->cv_ready);
    pthread_cond_broadcast(&j->cv_emit);
    pthread_mutex_unlock(&j->lock);
    return NULL;
}

/* --- 2-pass across GOP workers ---------------------------------------------
 *
 * Every other rate-control mode reaches the GOP-parallel path because none of
 * them carries state over a GOP boundary: ABR re-seeds abr_cum_target per
 * encoder, VBV re-primes its buffer full, CRF re-seeds its complexity
 * reference. Each GOP re-solves its own rate problem against the same target,
 * which is exactly why a GOP's bytes do not depend on which thread coded it.
 *
 * 2-pass is the one mode that does carry state, in both directions:
 *
 * pass 1 every worker would fopen(rc.stats, "w") on the SAME path and
 * truncate the others' lines -- last finisher wins.
 * pass 2 the reader slurps the whole file at encoder_open, sizes tp_target
 * from the whole stream's record count, and walks the records with a
 * bare tp_stats[tp_idx++] cursor that starts at 0. Every GOP would
 * plan itself against GOP 0's records and the entire clip's budget.
 *
 * So the exclusion at the call site is load-bearing, and the file format is
 * why: `type cplx bits qp` per record, matched to frames by POSITION alone,
 * with no frame index to seek on. Splitting it needs boundaries the file does
 * not have -- and they cannot be inferred by counting, because a frame dropped
 * on CAVLC overflow writes no record at all (rcp_drop, and the size == 0 early
 * return in w2_drain), so "records per GOP == frames per GOP" is not an
 * identity.
 *
 * The boundaries therefore get written down. Pass 1 gives each GOP its own
 * file and the merge stamps a marker ahead of each section:
 *
 * #gop <index> <first frame> <end frame> <records>
 *
 * Pass 2 splits on those markers, hands each worker its own section, and sizes
 * each worker's budget by that section's share of the global complexity sum --
 * NOT by its frame count. That distinction is the whole mode: an equal
 * per-frame budget per GOP would hit the target rate just as precisely while
 * refusing to move bits from an easy GOP to a hard one, which is the only
 * reason to run two passes.
 *
 * The markers are comments to the encoder's own reader, which skips them, so
 * one file still feeds the serial whole-stream solve unchanged -- that is what
 * keeps the conformance gate's 2-pass recon-match (serial pass 2, --dump-recon)
 * reading a stats file that a threaded pass 1 wrote. A file with no markers is
 * a serial pass 1's, and pass 2 stays on the serial path for it. */

#define TP_MARKER "#gop"
/* the fewest frames a VBV two-pass splits at (encode_threaded) */
#define TP_SEG_MIN 30

/* a pass-1 record the encoder takes: its type, finite costs under a ceiling
 * no picture comes near, and a frame QP, which pass 1 writes in 0..51 */
static int tp_record_ok(int type, double cplx, double bits, int qp, double mbits, double mcplx)
{
    return type >= 0 && type <= 2 && isfinite(cplx) && cplx >= 0.0 && cplx <= mcplx
        && isfinite(bits) && bits >= 0.0 && bits <= mbits && qp >= 0 && qp <= 51;
}

/* a picture's raw samples */
static double tp_pic_samples(const yah264_param_t *param)
{
    double mbs = (double)((param->width + 15) / 16) * ((param->height + 15) / 16);
    return mbs * (256.0 + 2.0 * 256.0 / (g_sub_w * g_sub_h));
}

/* the ceilings the encoder's reader puts on a record:
 * sixteen times the raw picture and a fixed allowance for headers, far past
 * what CABAC at QP 0 on noise or a tiny frame's headers reach, and only
 * there to keep the weights finite */
static double tp_pic_bits(const yah264_param_t *param)
{
    int d = g_api->depth > 8 ? g_api->depth : 8;
    return 16.0 * d * tp_pic_samples(param) + 1.0e6;
}

static double tp_pic_cplx(const yah264_param_t *param)
{
    int d = g_api->depth > 8 ? g_api->depth : 8;
    return 64.0 * (double)(1 << d) * tp_pic_samples(param) + 1.0e6;
}

/* a stats record's four leading fields as pass 1 writes them: integers
 * where it writes integers, and a fifth integer at most after them */
static int tp_parse_record(const char *ln, int *type, double *cplx, double *bits, int *qp)
{
    const char *p = ln;
    char *end;
    int n = 0;
    for (int f = 0; f < 5; f++) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\n' || *p == '\r' || !*p) break;
        double d = 0.0;
        long v = 0;
        if (f == 1 || f == 2) d = strtod(p, &end);
        else v = strtol(p, &end, 10);
        if (end == p || (*end && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r'))
            return 0;
        if (f == 0) *type = (int)v;
        else if (f == 1) *cplx = d;
        else if (f == 2) *bits = d;
        else if (f == 3) *qp = (int)v;
        p = end;
        n++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    return n >= 4 && *p == '\n';
}

static int tp_seg_on(const yah264_param_t *param)
{
    return param->rc.method == YAH264_RC_2PASS
        && param->rc.vbv_maxrate > 0 && param->rc.vbv_bufsize > 0;
}

/* whether the split counts a VBV: a pass 2 splits as its pass 1 did, which
 * records it, so a VBV on one pass only still finds the GOPs pass 1 coded */
static int tp_split_vbv(const yah264_param_t *param)
{
    int own = tp_seg_on(param);
    if (param->rc.method != YAH264_RC_2PASS || param->rc.pass < 2 || !param->rc.stats)
        return own;
    FILE *f = fopen(param->rc.stats, "r");
    if (!f) return own;
    char ln[256];
    int v = own, x;
    while (fgets(ln, sizeof ln, f) && ln[0] == '#') {
        if (sscanf(ln, "#vbv %d", &x) == 1) { v = x != 0; break; }
        /* markers with no #vbv ahead of them: a pass 1 from before the
         * line, and every one of those split on the plain grid */
        if (!strncmp(ln, TP_MARKER, strlen(TP_MARKER))) { v = 0; break; }
    }
    fclose(f);
    return v;
}

/* --- files a signal must not leave behind ----------------------------------
 *
 * Scratch files a two-pass makes beside the user's (pass 3's working copy,
 * the per-GOP stats files of a threaded run), and an output or recon this run
 * made before its encode starts, are removed on the way out, and
 * the signals in g_clean_sigs are a way out too. clean_start, before any
 * thread exists, blocks them in every thread and starts one that waits for
 * them: it takes g_clean_lock for writing, unlinks every registered path and
 * re-raises with the default action. A thread that makes a scratch file holds
 * the lock for reading across the create (clean_hold), so each file is made
 * before the unlink or not at all. A write to a closed pipe or past the
 * file-size limit raises SIGPIPE or SIGXFSZ: macOS sends it to the process,
 * so the waiter takes it and the run ends by that signal; a system that
 * sends it to the writing thread leaves it pending there, the write fails
 * with EPIPE or EFBIG, and the run ends through its write error. */
typedef struct clean_set {
    struct clean_set *next;
    int n;
    char **path;
} clean_set_t;

/* every signal whose default ends the run, but the crashes (SIGABRT,
 * SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP): a crashed run's state isn't one
 * to run cleanup code in */
static const int g_clean_sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE,
                                    SIGALRM, SIGXCPU, SIGXFSZ, SIGUSR1, SIGUSR2,
                                    SIGVTALRM, SIGPROF,
#ifdef SIGEMT
                                    SIGEMT,
#endif
#ifdef SIGSYS
                                    SIGSYS,
#endif
                                  };
static sigset_t g_clean_set;
static pthread_rwlock_t g_clean_lock = PTHREAD_RWLOCK_INITIALIZER;
static atomic_int g_clean_dying;
/* pushed whole, never freed: the waiter may walk it while a set is added */
static _Atomic(clean_set_t *) g_clean;

/* the output and recon this run made, until its encode starts (out_open,
 * out_cut): the waiter removes one only while its name still leads to the
 * file made, so one renamed away and replaced is left alone. Written under
 * clean_hold, read by the waiter under the write lock */
static struct { char *path; dev_t dev; ino_t ino; } g_clean_out[2];

/* remove the scratch files of a run that is ending; g_clean_dying is set */
static void clean_files(void)
{
    /* creates in flight finish first, but one stuck for seconds (a hung
     * mount) doesn't hold the signal off for good: past that the waiter
     * unlinks and raises anyway, and that one file may be left */
    for (int i = 0; i < 300 && pthread_rwlock_trywrlock(&g_clean_lock) != 0; i++)
        nanosleep(&(struct timespec){ 0, 10 * 1000 * 1000 }, NULL);
    /* without the lock the slots are read unguarded: the one writer is the
     * main thread, which starts no write once dying is set, and a write
     * already under way blocks only before naming a file or after dropping
     * it */
    for (clean_set_t *s = atomic_load(&g_clean); s; s = s->next)
        for (int i = 0; i < s->n; i++)
            if (s->path[i]) unlink(s->path[i]);
    for (int i = 0; i < 2; i++) {
        struct stat st;
        if (g_clean_out[i].path && stat(g_clean_out[i].path, &st) == 0
            && st.st_dev == g_clean_out[i].dev && st.st_ino == g_clean_out[i].ino)
            unlink(g_clean_out[i].path);
    }
}

/* End the run from any thread. _exit, since exit() would run the atexit hooks
 * and close stdio under the threads still running. */
static _Noreturn void die(const char *why)
{
    if (atomic_exchange(&g_clean_dying, 1))
        for (;;)
            pause();
    fprintf(stderr, "y264: %s\n", why);
    clean_files();
    control_fd_restore();
    _exit(1);
}

static void *clean_waiter(void *arg)
{
    (void)arg;
    int sig = 0;
    if (sigwait(&g_clean_set, &sig) != 0)
        return NULL;
    atomic_store(&g_clean_dying, 1);
    clean_files();
    signal(sig, SIG_DFL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, sig);
    pthread_sigmask(SIG_UNBLOCK, &one, NULL);
    raise(sig);
    _exit(128 + sig);       /* not reached: each of these ends the run by default */
}

/* writes: the run has scratch files to clean up while it writes (a
 * two-pass's); without them, a write's own signals are left as they were,
 * since the only scratch is the output, kept once the encode writes it.
 * only a signal still at its default is taken: one the parent left ignored
 * (nohup, a background job) or blocked stays that way, and one with a
 * handler already (a profiler's SIGPROF, set up before main) keeps it.
 * without the waiter thread, the signals stay as they were and the cleanup
 * is the normal exit's only */
static void clean_start(int writes)
{
    sigset_t cur;
    sigemptyset(&g_clean_set);
    pthread_sigmask(SIG_BLOCK, NULL, &cur);
    for (size_t i = 0; i < sizeof g_clean_sigs / sizeof *g_clean_sigs; i++) {
        struct sigaction old;
        if (!writes && (g_clean_sigs[i] == SIGPIPE || g_clean_sigs[i] == SIGXFSZ))
            continue;
        if (sigaction(g_clean_sigs[i], NULL, &old) == 0 && old.sa_handler == SIG_DFL
            && !(old.sa_flags & SA_SIGINFO) && !sigismember(&cur, g_clean_sigs[i]))
            sigaddset(&g_clean_set, g_clean_sigs[i]);
    }
    int any = 0;
    for (size_t i = 0; i < sizeof g_clean_sigs / sizeof *g_clean_sigs; i++)
        any |= sigismember(&g_clean_set, g_clean_sigs[i]) == 1;
    if (!any)
        return;
    pthread_sigmask(SIG_BLOCK, &g_clean_set, NULL);
    pthread_attr_t at;
    pthread_t t;
    int ok = pthread_attr_init(&at) == 0;
    ok = ok && pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED) == 0
            && pthread_create(&t, &at, clean_waiter, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!ok)
        pthread_sigmask(SIG_UNBLOCK, &g_clean_set, NULL);
}

/* around a scratch file's create: once the run is dying, wait for the end
 * instead of making a file the waiter has already passed */
static void clean_hold(void)
{
    pthread_rwlock_rdlock(&g_clean_lock);
    if (atomic_load(&g_clean_dying)) {
        pthread_rwlock_unlock(&g_clean_lock);
        for (;;)
            pause();
    }
}

static void clean_release(void)
{
    pthread_rwlock_unlock(&g_clean_lock);
}

/* publish n paths, copied, for the waiter: before their files exist, or
 * inside the clean_hold that makes them */
static void clean_register(char *const *paths, int n)
{
    clean_set_t *s = malloc(sizeof *s);
    char **p = calloc((size_t)(n > 0 ? n : 1), sizeof *p);
    if (!s || !p) { free(s); free(p); return; }
    for (int i = 0; i < n; i++) p[i] = paths[i] ? strdup(paths[i]) : NULL;
    s->n = n; s->path = p;
    s->next = atomic_load(&g_clean);
    while (!atomic_compare_exchange_weak(&g_clean, &s->next, s))
        ;
}

/* Pass 3 rewrites the stats file it reads, so one cut short would leave a
 * plan cut short behind it. It reads and rewrites a working copy beside the
 * file instead, and the copy replaces the file only when the run ends with 0;
 * any other end removes it and leaves the file as it was, or absent. When
 * --stats is a symlink to a file, the copy sits beside the target, so the
 * rename lands on it and the link keeps pointing at the new records; a
 * dangling one is replaced by the new file. */
static char *g_stats_tmp, *g_stats_final, *g_stats_shown;
static int g_stats_existed;

/* True for pass 3's working copy, the one stats path that is scratch */
static int stats_is_tmp(const char *path)
{
    return g_stats_tmp && path && !strcmp(path, g_stats_tmp);
}

/* the name to show for a stats path: the user's, for pass 3's working copy */
static const char *stats_shown(const char *path)
{
    return g_stats_tmp && path && !strcmp(path, g_stats_tmp) ? g_stats_shown : path;
}

static int stats_tmp_open(const char *path)
{
    /* a missing file is fine: pass 3 then runs without a plan and writes one */
    char *final = realpath(path, NULL);
    int existed = final != NULL;
    if (!final && errno != ENOENT) {
        fprintf(stderr, "y264: cannot read stats file '%s' (%s)\n", path, strerror(errno));
        return -1;
    }
    if (!final && !(final = strdup(path))) return -1;
    FILE *in = NULL;
    struct stat sst;
    if (existed && (!(in = fopen(final, "rb")) || fstat(fileno(in), &sst) != 0)) {
        fprintf(stderr, "y264: cannot read stats file '%s' (%s)\n", path, strerror(errno));
        if (in) fclose(in);
        free(final);
        return -1;
    }
    size_t n = strlen(final) + 16;
    char *tmp = malloc(n);
    if (!tmp) { if (in) fclose(in); free(final); return -1; }
    snprintf(tmp, n, "%s.p3tmp.XXXXXX", final);
    /* mkstemp names the copy only as it makes it: register it inside */
    clean_hold();
    int fd = mkstemp(tmp);
    int err = errno;
    if (fd >= 0) clean_register(&tmp, 1);
    clean_release();
    if (fd < 0) {
        fprintf(stderr, "y264: cannot make pass 3's working copy of '%s' beside it (%s)\n",
                path, strerror(err));
        if (in) fclose(in);
        free(final); free(tmp);
        return -1;
    }
    int ok = 1;
    err = 0;
    if (!existed) {
        /* the encoder finds no file, warns, and writes the copy from scratch;
         * its warning names the copy, so say whose it is */
        close(fd);
        unlink(tmp);
        fprintf(stderr, "y264: no stats file '%s': pass 3 writes it through the working "
                "copy '%s' the warning below names\n", path, tmp);
    } else {
        /* the file that replaces the stats file keeps its permissions */
        fchmod(fd, sst.st_mode & 07777);
        FILE *out = fdopen(fd, "wb");
        char buf[65536];
        size_t got;
        ok = out != NULL;
        while (ok && (got = fread(buf, 1, sizeof buf, in)) > 0)
            if (fwrite(buf, 1, got, out) != got) { ok = 0; err = errno; }
        if (ok && ferror(in)) { ok = 0; err = errno; }
        if (!out) { err = errno; close(fd); }
        else if (fclose(out) != 0 && ok) { ok = 0; err = errno; }
        fclose(in);
    }
    if (!ok) {
        fprintf(stderr, "y264: cannot copy '%s' to pass 3's working copy '%s' (%s)\n",
                path, tmp, strerror(err));
        unlink(tmp);
        free(final); free(tmp);
        return -1;
    }
    g_stats_tmp = tmp;
    g_stats_final = final;
    g_stats_shown = strdup(path);
    g_stats_existed = existed;
    return g_stats_shown ? 0 : -1;
}

/* --- the files one run reads and writes are distinct ----------------------
 *
 * Which names are one file is the filesystem's call (case, Unicode
 * normalization, symlinks, firmlinks), so the check compares open
 * descriptors and stat, never names. The output and the recon are opened
 * without truncation, created only if absent (O_EXCL), and compared with the
 * input's descriptor (standard input included) and the stats path, which
 * by then resolves to them if it names them. Only then are they truncated;
 * on a clash only a file this run created goes. A name that stands for a
 * descriptor ("-", /dev/stdout, /dev/fd/N) is that descriptor, never
 * truncated. A character device (/dev/null, a terminal), a socket or a FIFO
 * is never the same file as another. */
typedef struct { int have; dev_t dev; ino_t ino; } file_id_t;

/* follow one symlink: the name it points at, relative to the link's own
 * directory; 0 when path isn't a link */
static int follow_link(char *path, size_t cap)
{
    char lnk[PATH_MAX], next[PATH_MAX];
    ssize_t n = readlink(path, lnk, sizeof lnk - 1);
    if (n < 0) return 0;
    lnk[n] = '\0';
    const char *slash = strrchr(path, '/');
    if (lnk[0] == '/' || !slash)
        snprintf(next, sizeof next, "%s", lnk);
    else
        snprintf(next, sizeof next, "%.*s%s", (int)(slash - path) + 1, path, lnk);
    snprintf(path, cap, "%s", next);
    return 1;
}

/* resolve the directory part of cur in place, so /dev//stdout, //dev/fd/1
 * and a link to /dev spell the plain names; 0 when it can't be resolved or
 * the result wouldn't fit */
static int canon_dir(char *cur, size_t cap)
{
    const char *slash = strrchr(cur, '/');
    char dir[PATH_MAX], rdir[PATH_MAX], tmp[PATH_MAX];
    snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - cur) + (slash == cur) : 1,
             slash ? cur : ".");
    if (!realpath(dir, rdir)) return 0;
    int n = snprintf(tmp, sizeof tmp, "%s/%s", strcmp(rdir, "/") ? rdir : "",
                     slash ? slash + 1 : cur);
    if (n < 0 || (size_t)n >= sizeof tmp || (size_t)n >= cap) return 0;
    memcpy(cur, tmp, (size_t)n + 1);
    return 1;
}

/* the descriptor a name stands for, or -1 for an ordinary path: "-" is
 * std_fd (-1 where "-" is a plain name), and /dev/stdin, /dev/stdout,
 * /dev/stderr and /dev/fd/N, as written or reached through symlinks, are
 * those descriptors. Read off the names, not realpath, which for a
 * descriptor open on a file returns a name of its own */
static int name_fd(const char *path, int std_fd)
{
    if (!strcmp(path, "-")) return std_fd;
    static const char *const std_names[] = { "/dev/stdin", "/dev/stdout", "/dev/stderr" };
    char cur[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", path);
    for (int hop = 0; hop < 40; hop++) {
        if (!canon_dir(cur, sizeof cur))
            return -1;
        for (int i = 0; i < 3; i++)
            if (!strcmp(cur, std_names[i])) return i;
        /* /dev/fd/N, and where Linux resolves /dev/fd to: /proc/<pid>/fd/N
         * (checked before following, since that link leads to the file) */
        char proc[64];
        snprintf(proc, sizeof proc, "/proc/%ld/fd/", (long)getpid());
        const char *pre[] = { "/dev/fd/", "/proc/self/fd/", proc };
        for (int i = 0; i < 3; i++) {
            size_t k = strlen(pre[i]);
            if (strncmp(cur, pre[i], k) || cur[k] < '0' || cur[k] > '9') continue;
            char *e;
            long n = strtol(cur + k, &e, 10);
            if (*e == '\0' && n <= INT_MAX) return (int)n;
        }
        if (!follow_link(cur, sizeof cur)) break;
    }
    return -1;
}

/* True when the name leads into the device filesystem (/dev, /dev/fd):
 * whatever it names there isn't a file of the user's to truncate or delete.
 * The last component's links are followed and only the directory part is
 * resolved: realpath of the whole of /dev/fd/1 open on a file answers with
 * the file's own name */
static int on_devfs(const char *path)
{
    char cur[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", path);
    for (int hop = 0; hop < 40; hop++)
        if (!canon_dir(cur, sizeof cur) || !follow_link(cur, sizeof cur))
            break;
    if (!canon_dir(cur, sizeof cur)) return 0;
    char *slash = strrchr(cur, '/');
    if (slash == cur) slash[1] = '\0'; else *slash = '\0';
    struct stat dev, dir;
    return stat("/dev", &dev) == 0 && stat(cur, &dir) == 0 && dir.st_dev == dev.st_dev;
}

/* sockets and FIFOs (a socket shared by stdin and stdout under inetd) and
 * character devices are never one file with another: nothing in them can
 * be truncated or read back */
static file_id_t file_id(int fd, const char *path)
{
    file_id_t id = { 0, 0, 0 };
    struct stat st;
    int ok = fd >= 0 ? fstat(fd, &st) == 0 : (path && stat(path, &st) == 0);
    if (ok && !S_ISCHR(st.st_mode) && !S_ISSOCK(st.st_mode) && !S_ISFIFO(st.st_mode)) {
        id.have = 1; id.dev = st.st_dev; id.ino = st.st_ino;
    }
    return id;
}

static int id_same(file_id_t a, file_id_t b)
{
    return a.have && b.have && a.dev == b.dev && a.ino == b.ino;
}

/* a file this run writes, opened but not yet truncated */
typedef struct { int fd, made, trunc; const char *path; } out_file_t;

/* inside the clean_hold around a create: name the file made for the waiter */
static void out_clean_add(int slot, const char *path, int fd)
{
    struct stat st;
    char *real = realpath(path, NULL);
    if (real && fstat(fd, &st) == 0) {
        g_clean_out[slot].path = real;
        g_clean_out[slot].dev = st.st_dev;
        g_clean_out[slot].ino = st.st_ino;
    } else {
        free(real);
    }
}

static int out_open(out_file_t *f, const char *path, int slot)
{
    f->path = path; f->made = 0; f->trunc = 0;
    /* a descriptor's file (/dev/stdout however spelled) isn't ours to
     * truncate; any other file is, as main truncates it, whoever else
     * holds it open */
    /* a descriptor's name is that descriptor, duplicated: opening the path
     * would on Linux start a new description at offset 0 without O_APPEND,
     * and write over what the shell put there */
    int dfd = name_fd(path, -1);
    if (dfd >= 0) {
        f->fd = dup(dfd);
        return f->fd;
    }
    if (on_devfs(path)) {
        f->fd = open(path, O_WRONLY);
        return f->fd;
    }
    /* a create and its naming for the waiter are one step to a signal; the
     * plain opens below may block (a FIFO), so they stay outside it */
    clean_hold();
    f->fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    int err = errno;
    if (f->fd >= 0) out_clean_add(slot, path, f->fd);
    clean_release();
    errno = err;
    if (f->fd >= 0) { f->made = 1; return f->fd; }
    if (errno != EEXIST) return -1;
    f->fd = open(path, O_WRONLY);
    if (f->fd < 0 && errno == ENOENT) {
        /* a dangling symlink: O_EXCL won't follow it, so make the name it
         * leads to */
        char cur[PATH_MAX];
        snprintf(cur, sizeof cur, "%s", path);
        for (int hop = 0; hop < 40 && follow_link(cur, sizeof cur); hop++)
            ;
        clean_hold();
        f->fd = open(cur, O_WRONLY | O_CREAT | O_EXCL, 0666);
        err = errno;
        if (f->fd >= 0) out_clean_add(slot, cur, f->fd);
        clean_release();
        errno = err;
        f->made = f->fd >= 0;
        if (f->fd >= 0 || errno != EEXIST)
            return f->fd;
        /* another process made it just now: open it as an existing file */
        f->fd = open(cur, O_WRONLY);
    }
    struct stat st;
    f->trunc = f->fd >= 0 && fstat(f->fd, &st) == 0 && S_ISREG(st.st_mode) && !on_devfs(path);
    return f->fd;
}

/* the run's output and recon, so a later stop can take back files it made */
static out_file_t g_of = { -1, 0, 0, NULL }, g_rf = { -1, 0, 0, NULL };
/* set once the encode may write them: before it, a failed run takes back
 * the files it made and leaves the others untouched */
static int g_out_begun;

/* the encode starts: cut a file that was there, and keep what follows */
static int out_cut(void)
{
    if (g_out_begun) return 0;
    const char *tfail = g_of.trunc && ftruncate(g_of.fd, 0) != 0 ? "the output"
                      : g_rf.trunc && ftruncate(g_rf.fd, 0) != 0 ? "the recon" : NULL;
    if (tfail) {
        fprintf(stderr, "y264: cannot truncate %s (%s)\n", tfail, strerror(errno));
        return -1;
    }
    clean_hold();
    for (int i = 0; i < 2; i++) {
        free(g_clean_out[i].path);
        g_clean_out[i].path = NULL;
    }
    clean_release();
    g_out_begun = 1;
    return 0;
}

/* undo an out_open: close, and remove the file only if this run made it
 * and the name (through any symlink) still leads to that very file */
static void out_unmake(out_file_t *f)
{
    struct stat a, b;
    int open_ok = fstat(f->fd, &a) == 0;
    char *real = f->made ? realpath(f->path, NULL) : NULL;
    /* the waiter's slot goes with the file, matched by the open file and not
     * the name: left set, a signal after the close could take a new file
     * that reuses the inode */
    clean_hold();
    for (int i = 0; f->made && open_ok && i < 2; i++)
        if (g_clean_out[i].path && g_clean_out[i].dev == a.st_dev
            && g_clean_out[i].ino == a.st_ino) {
            free(g_clean_out[i].path);
            g_clean_out[i].path = NULL;
        }
    if (real && open_ok && stat(real, &b) == 0
        && a.st_dev == b.st_dev && a.st_ino == b.st_ino)
        unlink(real);
    clean_release();
    free(real);
}

static void out_drop(out_file_t *f)
{
    if (f->fd < 0) return;
    out_unmake(f);
    close(f->fd);
    f->fd = -1;
}

/* out_drop for a file already handed to a FILE: the check runs on the
 * open descriptor, then the FILE closes it (or the descriptor, with none) */
static void out_forget(out_file_t *f, FILE *fp)
{
    if (f->fd < 0) { if (fp) fclose(fp); return; }
    out_unmake(f);
    if (fp) fclose(fp); else close(f->fd);
    f->fd = -1;
}

/* the input, the stream and the recon as the clash check saw them, so the
 * stats file can be checked again once the encoder has made it */
static file_id_t g_run_files[3];

/* True when the stats path, made by now, is one of the run's other files:
 * a name created between the clash check and the encoder's own open (by
 * another process) slips past the first check. There is still a window
 * between this stat and the open, which only the library could close */
static int stats_now_clash(const char *stats)
{
    if (!stats) return 0;
    int sfd = name_fd(stats, -1);
    file_id_t st = file_id(sfd, sfd >= 0 ? NULL : stats);
    for (int i = 0; i < 3; i++)
        if (id_same(st, g_run_files[i])) {
            fprintf(stderr, "y264: --stats '%s' became the same file as %s; stopping before "
                    "a frame is written\n", stats_shown(stats),
                    i == 0 ? "the input" : i == 1 ? "the output" : "the recon");
            return 1;
        }
    return 0;
}

/* the clash between the run's files, or NULL: the stats file against the
 * stream, the recon and the input, and the stream, the recon and the input
 * against one another */
static const char *files_clash(int in_fd, int out_fd, int recon_fd, const char *stats)
{
    file_id_t in = file_id(in_fd, NULL), out = file_id(out_fd, NULL);
    file_id_t recon = recon_fd >= 0 ? file_id(recon_fd, NULL) : (file_id_t){ 0, 0, 0 };
    g_run_files[0] = in; g_run_files[1] = out; g_run_files[2] = recon;
    file_id_t st = { 0, 0, 0 };
    if (stats) {
        int sfd = name_fd(stats, -1);
        st = file_id(sfd, sfd >= 0 ? NULL : stats);
    }
    return id_same(st, out)   ? "--stats and -o"
         : id_same(st, recon) ? "--stats and --dump-recon"
         : id_same(st, in)    ? "--stats and the input"
         : id_same(out, in)   ? "-o and the input"
         : id_same(recon, out) ? "--dump-recon and -o"
         : id_same(recon, in) ? "--dump-recon and the input" : NULL;
}

/* the run's end: keep pass 3's copy on success, drop it otherwise */
static int stats_tmp_finish(int rc)
{
    if (!g_stats_tmp) return rc;
    if (rc == 0) {
        clean_hold();                   /* a signal from here on ends after it */
        int moved = rename(g_stats_tmp, g_stats_final) == 0, err = errno;
        clean_release();
        if (!moved) {
            fprintf(stderr, "y264: cannot move pass 3's working copy '%s' over '%s' (%s)\n",
                    g_stats_tmp, g_stats_shown, strerror(err));
            rc = 1;
        }
    }
    if (rc != 0) {
        unlink(g_stats_tmp);
        /* the messages above may name the copy, which is gone now */
        if (g_stats_existed)
            fprintf(stderr, "y264: pass 3 worked on a copy of '%s' ('%s'); '%s' is "
                    "unchanged\n", g_stats_shown, g_stats_tmp, g_stats_shown);
        else
            fprintf(stderr, "y264: pass 3 worked on '%s' for '%s'; no '%s' was made\n",
                    g_stats_tmp, g_stats_shown, g_stats_shown);
    }
    free(g_stats_tmp); free(g_stats_final); free(g_stats_shown);
    g_stats_tmp = g_stats_final = g_stats_shown = NULL;
    return rc;
}

static char *tp_gop_path(const char *base, const char *tag, int g)
{
    size_t n = strlen(base) + 64;
    char *s = xmalloc(n);
    snprintf(s, n, "%s.%s%d.%ld", base, tag, g, (long)getpid());
    return s;
}

static void tp_free_paths(char **paths, int n, int unlink_them)
{
    if (!paths) return;
    for (int i = 0; i < n; i++) {
        if (!paths[i]) continue;
        if (unlink_them) unlink(paths[i]);
        free(paths[i]);
    }
    free(paths);
}

/* True if the stats file holds a line that isn't a '#' one */
static int tp_stats_have_records(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char ln[256];
    int found = 0;
    while (!found && fgets(ln, sizeof ln, f))
        found = ln[0] != '#' && ln[strspn(ln, " \t\r\n")] != '\0';
    fclose(f);
    return found;
}

/* True if the stats file was written by a threaded pass 1, i.e. carries the GOP
 * markers pass 2 needs to split it. Called before the input is read, so it can
 * only look at the file. */
static int tp_stats_have_markers(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char ln[256];
    int found = 0;
    while (fgets(ln, sizeof ln, f)) {
        found = !strncmp(ln, TP_MARKER, strlen(TP_MARKER));
        if (!found && (ln[0] == '#' || ln[0] == '\n' || ln[0] == '\0'))
            continue;                           /* the header, or a line nobody reads */
        break;                                  /* first real line decides */
    }
    fclose(f);
    return found;
}

/* Concatenate the per-GOP pass-1 files into the user's stats path, in GOP
 * order, each section preceded by its marker. Returns 0 on success. */
static int tp_merge_pass1(const char *out_file, char *const *gop_stats,
                          const int *gstart, int n_gops, const yah264_param_t *param,
                          int split_vbv)
{
    const char *out_path = stats_shown(out_file);
    /* a GOP's file holds a record a picture, or its encode failed to write
     * them all: check every GOP before the stats file is touched */
    int fields = param->interlaced ? 2 : 1;
    for (int g = 0; g < n_gops; g++) {
        FILE *in = gop_stats[g] ? fopen(gop_stats[g], "r") : NULL;
        char ln[256];
        long nrec = 0, want = (long)(gstart[g + 1] - gstart[g]) * fields;
        int cut = 0;
        while (in && fgets(ln, sizeof ln, in)) {
            if (ln[0] == '#' || ln[0] == '\n' || ln[0] == '\0') continue;
            if (strchr(ln, '\n')) nrec++;
            else cut = 1;
        }
        if (in) fclose(in);
        if (!in || cut || nrec != want) {
            fprintf(stderr, "y264: GOP %d's stats hold %ld whole record(s) for %ld picture(s)%s, "
                    "so '%s' isn't written\n", g, nrec, want, cut ? " and one cut short" : "",
                    out_path);
            return -1;
        }
    }
    /* pass 3's is its working copy; pass 1's is the user's own, whose open
     * may block (a FIFO) and must not hold a signal off */
    if (stats_now_clash(out_file))
        return -1;
    int scratch = stats_is_tmp(out_file);
    if (scratch) clean_hold();
    FILE *out = fopen(out_file, "w");
    if (scratch) clean_release();
    if (!out) {
        fprintf(stderr, "y264: cannot write stats file '%s'\n", out_path);
        return -1;
    }
    /* one thread codes with tools more threads don't, so pass 2 checks
     * that it runs at the same kind (the encoder's stats reader) */
    fprintf(out, "#threads %d\n", param->threads);
    /* and what the split was cut by, which pass 2 splits by in turn */
    fprintf(out, "#keyint %d\n#vbv %d\n#fields %d\n", param->keyint, split_vbv,
            param->interlaced ? 1 : 0);
    /* and that it ends in a count of its records: a reader on one encoder
     * has no GOP schedule to miss a dropped tail section against */
    fputs("#has-end 1\n", out);
    long total = 0;
    for (int g = 0; g < n_gops; g++) {
        FILE *in = gop_stats[g] ? fopen(gop_stats[g], "r") : NULL;
        char ln[256];
        if (!in) {                              /* read above; gone since */
            fprintf(stderr, "y264: cannot read '%s' (%s)\n", gop_stats[g], strerror(errno));
            fclose(out);
            return -1;
        }
        fprintf(out, TP_MARKER " %d %d %d %d\n", g, gstart[g], gstart[g + 1],
                (gstart[g + 1] - gstart[g]) * fields);
        total += (long)(gstart[g + 1] - gstart[g]) * fields;
        while (fgets(ln, sizeof ln, in))
            if (ln[0] != '#' && ln[0] != '\n' && ln[0] != '\0') fputs(ln, out);
        fclose(in);
    }
    fprintf(out, "#end %ld\n", total);
    /* a write that failed early can leave a later flush, and fclose, clean */
    int werr = fflush(out) != 0 || ferror(out);
    if (fclose(out) != 0 || werr) {
        fprintf(stderr, "y264: error writing stats file '%s'\n", out_path);
        return -1;
    }
    return 0;
}

/* under a VBV a GOP spends at most what the cap delivers over it plus half
 * the buffer; past that its share of the budget is never spent, so a capped
 * GOP keeps its cap and the rest goes to the others by weight. with the cap
 * at or under the target the channel delivers the cap whatever a GOP spends,
 * and what its buffer can't hold is lost, so a GOP also gets at least what
 * arrives over it, less half the buffer: then the shares are one water level
 * between the two bounds that sums to the whole */
static void tp_split_cap(const yah264_param_t *param, double *target, const double *w,
                         const long *rec, int n_gops, double rps)
{
    double size = param->rc.vbv_bufsize * 1000.0;
    double rate = param->rc.vbv_maxrate * 1000.0 / rps;
    double total = 0.0;
    for (int g = 0; g < n_gops; g++)
        total += target[g];
    if (param->rc.vbv_maxrate <= param->rc.bitrate) {
        /* bisect the level: the sum is monotone in it, and a fixed number of
         * halvings keeps the split the same on every run */
        double hi = 1.0, wsum = 0.0, lsum = 0.0, csum = 0.0;
        for (int g = 0; g < n_gops; g++) {
            double lo = rec[g] * rate - 0.5 * size, cap = rec[g] * rate + 0.5 * size;
            wsum += w[g];
            lsum += lo > 0.0 ? lo : 0.0;
            csum += cap;
            if (w[g] > 0.0 && cap / w[g] > hi) hi = cap / w[g];
        }
        if (wsum <= 0.0 || lsum >= total || csum <= total) {
            /* no level fits: every GOP at the bound that comes closest */
            for (int g = 0; g < n_gops; g++) {
                double lo = rec[g] * rate - 0.5 * size, cap = rec[g] * rate + 0.5 * size;
                target[g] = csum <= total ? cap : lo > 0.0 ? lo : 0.0;
            }
            return;
        }
        double lo_l = 0.0, hi_l = hi;
        for (int it = 0; it < 200; it++) {
            double mid = 0.5 * (lo_l + hi_l), sum = 0.0;
            for (int g = 0; g < n_gops; g++) {
                double lo = rec[g] * rate - 0.5 * size, cap = rec[g] * rate + 0.5 * size;
                double t = mid * w[g];
                sum += t < lo ? lo : t > cap ? cap : t;
            }
            if (sum < total) lo_l = mid; else hi_l = mid;
        }
        for (int g = 0; g < n_gops; g++) {
            double lo = rec[g] * rate - 0.5 * size, cap = rec[g] * rate + 0.5 * size;
            double t = hi_l * w[g];
            target[g] = t < lo ? lo : t > cap ? cap : t;
        }
        return;
    }
    char *fixed = calloc((size_t)n_gops, 1);
    if (!fixed)
        return;
    for (int pass = 0; pass < n_gops; pass++) {
        double left = total, wf = 0.0;
        for (int g = 0; g < n_gops; g++) {
            if (fixed[g]) left -= target[g];
            else wf += w[g];
        }
        if (wf <= 0.0 || left <= 0.0)
            break;
        int more = 0;
        for (int g = 0; g < n_gops; g++) {
            if (fixed[g]) continue;
            target[g] = left * w[g] / wf;
            double cap = rec[g] * rate + 0.5 * size;
            if (target[g] > cap) { target[g] = cap; fixed[g] = 1; more = 1; }
        }
        if (!more)
            break;
    }
    free(fixed);
}

/* the levels a VBV pass 2's GOPs join at, written into the sections with the
 * record that opens the next GOP: the buffer walked over the GOP budgets at
 * the cap's refill, and no less than the next key at the qscale its GOP's
 * budget averages, over --ipratio. a GOP after the first starts there and
 * the one before is held to leave that much; half the buffer left a CBR
 * buffer's top unspent. static in the split, so it doesn't move with the
 * worker count */
static void tp_split_joins(const yah264_param_t *param, FILE **out, char (*first)[2][256],
                           const long *rec, const double *cw, const double *target,
                           int n_gops, double rps)
{
    double size = param->rc.vbv_bufsize * 1000.0;
    double rate = param->rc.vbv_maxrate * 1000.0 / rps;
    /* the encoder's I/P ratio, which --ipratio sets through this variable */
    const char *ev = y264_env("Y264_TP_IPF");
    double ipf = ev ? atof(ev) / 100.0 : 1.4;
    if (ipf < 1.0) ipf = 1.4;
    double f = size;
    if (param->rc.vbv_init > 0)
        f = param->rc.vbv_init <= 1.0 ? param->rc.vbv_init * size : param->rc.vbv_init * 1000.0;
    if (f > size) f = size;
    /* a field-coded key is its field pair */
    int fields = param->interlaced ? 2 : 1;
    for (int g = 0; g + 1 < n_gops; g++) {
        f += rec[g] * rate - target[g];
        if (f > size) f = size;
        if (!out[g] || !first[g + 1][0][0])
            continue;
        double key = 0.0;
        for (int k = 0; k < fields && k < rec[g + 1]; k++) {
            int type, qp;
            double cplx, bits;
            if (sscanf(first[g + 1][k], "%d %lf %lf %d", &type, &cplx, &bits, &qp) != 4)
                break;
            fprintf(out[g], "#next %s", first[g + 1][k]);
            double qavg = target[g + 1] > 0.0 ? cw[g + 1] / target[g + 1] : 0.0;
            if (qavg > 0.0)
                key += (bits + 1.0) * pow(2.0, (qp - 12) / 6.0) / (qavg / ipf);
        }
        double j = f > key / 0.9 ? f : key / 0.9;
        if (j > 0.97 * size) j = 0.97 * size;
        if (j < 0.1 * size) j = 0.1 * size;
        fprintf(out[g], "#exit %.0f\n", j);
        fprintf(out[g], "#key %.0f\n", key);
        if (out[g + 1])
            fprintf(out[g + 1], "#join %.0f\n", j);
    }
    /* with the cap at or under the target the last GOP leaves the walked
     * level too: a buffer it drains is spent on top of its budget */
    int g = n_gops - 1;
    if (g > 0 && out[g] && param->rc.vbv_maxrate <= param->rc.bitrate) {
        f += rec[g] * rate - target[g];
        if (f > size) f = size;
        double j = f;
        if (j > 0.97 * size) j = 0.97 * size;
        if (j < 0.1 * size) j = 0.1 * size;
        fprintf(out[g], "#exit %.0f\n", j);
    }
}

/* Split a marked stats file into one file per GOP and size each GOP's pass-2
 * budget by its share of the global complexity sum. Returns 0 on success, -1 if
 * the file's sections do not describe the GOP split pass 2 computed (different
 * --frames, --keyint or cut-split between the passes), which is unrecoverable
 * and must not be papered over -- positional stats applied to the wrong frames
 * is precisely the silent-garbage case this format change exists to stop. */
static int tp_split_pass2(const char *in_file, char **gop_stats, double *gop_target,
                          const int *gstart, int n_gops, int bitrate, double rps,
                          const yah264_param_t *param)
{
    const char *in_path = stats_shown(in_file);
    FILE *in = fopen(in_file, "r");
    if (!in) {
        fprintf(stderr, "y264: cannot read stats file '%s'\n", in_path);
        return -1;
    }
    double *w = calloc((size_t)n_gops, sizeof(double));
    double *cw = calloc((size_t)n_gops, sizeof(double));
    long *rec = calloc((size_t)n_gops, sizeof(long));
    long *want = calloc((size_t)n_gops, sizeof(long));
    FILE **out = calloc((size_t)n_gops, sizeof(FILE *));
    char (*first)[2][256] = calloc((size_t)n_gops, sizeof *first);
    if (!w || !cw || !rec || !want || !out || !first) {
        free(w); free(cw); free(rec); free(want); free(out); free(first);
        fclose(in);
        fprintf(stderr, "y264: out of memory splitting '%s'\n", in_path);
        return -2;
    }
    long total_rec = 0;
    double total_w = 0.0;
    int cur = -1, bad = 0;
    char ln[256];

    while (fgets(ln, sizeof ln, in)) {
        if (ln[0] == '\n' || ln[0] == '\0') continue;
        /* the encoder checks it, in the priming open, which reads this whole
         * file before any GOP's own section exists */
        if (!strncmp(ln, "#threads", 8) || !strncmp(ln, "#vbv", 4) || !strncmp(ln, "#fields", 7))
            continue;
        int ki;
        if (!strncmp(ln, "#keyint", 7) && sscanf(ln, "#keyint %d", &ki) != 1) {
            fprintf(stderr, "y264: stats file '%s' has a malformed #keyint line\n", in_path);
            bad = 1; break;
        }
        if (sscanf(ln, "#keyint %d", &ki) == 1) {
            /* two keyints can cut the same split, so the markers alone don't say */
            if (ki != param->keyint) {
                fprintf(stderr, "y264: stats file '%s' comes from a pass 1 at --keyint %d, "
                        "and this pass runs at --keyint %d\n", in_path, ki, param->keyint);
                bad = 1; break;
            }
            continue;
        }
        if (!strncmp(ln, TP_MARKER, strlen(TP_MARKER))) {
            int g, s, e;
            long nr;
            if (sscanf(ln + strlen(TP_MARKER), "%d %d %d %ld", &g, &s, &e, &nr) != 4) {
                fprintf(stderr, "y264: malformed GOP marker in '%s'\n", in_path);
                bad = 1; break;
            }
            /* a record a picture, two a frame under field coding: more than
             * one a frame is a field-coded pass 1, and no more is a frame one */
            if (nr > 0 && e > s && (nr > e - s) != (param->interlaced != 0)) {
                fprintf(stderr, "y264: stats file '%s' comes from a pass 1 %s --tff/--bff, and "
                        "this pass runs %s; run both passes with the same field order\n", in_path,
                        nr > e - s ? "with" : "without", param->interlaced ? "with" : "without");
                bad = 1; break;
            }
            if (nr <= 0 || e <= s || nr > (long)(e - s) * (param->interlaced ? 2 : 1)) {
                fprintf(stderr, "y264: GOP marker %d in '%s' counts %ld records for "
                        "frames %d..%d\n", g, in_path, nr, s, e);
                bad = 1; break;
            }
            /* in order, each once: a repeated one would reopen its file */
            if (g != cur + 1) {
                fprintf(stderr, "y264: stats file '%s' has GOP marker %d out of order\n",
                        in_path, g);
                bad = 1; break;
            }
            if (g < 0 || g >= n_gops || s != gstart[g] || e != gstart[g + 1]) {
                fprintf(stderr, "y264: stats file '%s' describes a different GOP "
                        "split than this pass (marker %d = frames %d..%d)%s\n",
                        in_path, g, s, e,
                        g >= 0 && g < n_gops ? "" : " -- GOP count differs");
                bad = 1; break;
            }
            cur = g;
            want[g] = nr;
            clean_hold();
            out[g] = fopen(gop_stats[g], "w");
            clean_release();
            if (!out[g]) {
                fprintf(stderr, "y264: cannot write '%s'\n", gop_stats[g]);
                bad = 1; break;
            }
            /* the encoder reads #next, #join, #exit and #key only under this */
            fputs("#split\n", out[g]);
            continue;
        }
        if (cur < 0 && ln[0] == '#')            /* a line this reader doesn't know */
            continue;
        if (cur < 0) {                          /* records before any marker */
            fprintf(stderr, "y264: stats file '%s' has records outside any GOP\n",
                    in_path);
            bad = 1; break;
        }
        int type, qp;
        double cplx, bits;
        if (ln[0] == '#')                       /* the record count below says if it mattered */
            continue;
        /* what the encoder would stop at: here the whole file is refused */
        /* a record ends in its newline: one cut short ("51" read as "5")
         * would code something else without a word */
        if (!tp_parse_record(ln, &type, &cplx, &bits, &qp)
            || !tp_record_ok(type, cplx, bits, qp, tp_pic_bits(param), tp_pic_cplx(param))) {
            fprintf(stderr, "y264: stats file '%s' has a malformed record in GOP %d\n",
                    in_path, cur);
            bad = 1; break;
        }
        fputs(ln, out[cur]);
        if (rec[cur] < 2)
            memcpy(first[cur][rec[cur]], ln, sizeof ln);
        /* Not on the dispatch table on purpose: this is a pure function of a
         * stats record's (bits, qp) with the same constants in both libraries,
         * so the 8-bit copy is the 10-bit answer. It stays off the table so
         * the table only carries calls where the depth can matter. */
        double q = yah264_2pass_stat_weight(bits, qp);
        w[cur] += q; total_w += q;
        cw[cur] += (bits + 1.0) * pow(2.0, (qp - 12) / 6.0);
        rec[cur]++; total_rec++;
    }
    fclose(in);

    /* A section that opened but got no records leaves an empty file, which the
 * encoder reads as "no stats" and codes at base QP. Say so rather than let
 * it look like a plausible encode. */
    if (!bad) {
        for (int g = 0; g < n_gops; g++) {
            if (!rec[g]) {
                fprintf(stderr, "y264: stats file '%s' has no records for GOP %d "
                        "(frames %d..%d)\n", in_path, g, gstart[g], gstart[g + 1]);
                bad = 1;
            } else if (rec[g] != want[g]) {
                fprintf(stderr, "y264: stats file '%s' holds %ld records for GOP %d, "
                        "its marker says %ld\n", in_path, rec[g], g, want[g]);
                bad = 1;
            }
        }
    }

    for (int g = 0; !bad && g < n_gops; g++)
        if (!isfinite(w[g]) || !isfinite(cw[g])) bad = 1;
    if (bad || total_rec == 0 || !isfinite(total_w) || total_w <= 0.0) {
        for (int g = 0; g < n_gops; g++)
            if (out[g]) fclose(out[g]);
        free(w); free(cw); free(rec); free(want); free(out); free(first);
        return -1;
    }

    /* The whole clip's budget, computed exactly as the serial reader computes
 * it -- from the RECORD count, not the frame count, so a dropped frame
 * moves both paths' targets the same way, at rps records a second (two a
 * frame under field coding). Each GOP then takes the share its own
 * complexity earns. */
    double total_target = (double)(bitrate > 0 ? bitrate : 1000) * 1000.0
                        * (double)total_rec / rps;
    for (int g = 0; g < n_gops; g++)
        gop_target[g] = total_target * w[g] / total_w;
    if (param->rc.vbv_maxrate > 0 && param->rc.vbv_bufsize > 0) {
        tp_split_cap(param, gop_target, w, rec, n_gops, rps);
        tp_split_joins(param, out, first, rec, cw, gop_target, n_gops, rps);
    }
    for (int g = 0; g < n_gops; g++)
        if (out[g]) fclose(out[g]);
    free(w); free(cw); free(rec); free(want); free(out); free(first);
    return 0;
}

/* ---- input memory guard -------------------------------------------------
 *
 * Prices the read-ahead window, or the whole clip for a piped --cut-split.
 * Running out ends in the OOM killer, which tells the user nothing. Refuse
 * first, and name the number.
 *
 * Sitting on top of the frames, and NOT in the arithmetic below: spare frames
 * in blocks that are still held, and a fixed per-worker encoder cost (~330 MiB
 * for one 1080p worker at --threads 1, ~+50 MiB for a second). Both live inside
 * the headroom the share leaves. */
#define Y264_INPUT_MEM_SHARE 0.50
/* The input store's ceiling under hungry GOP workers, as a share of
 * y264_usable_ram(), for frames above 1080p. */
#define Y264_STORE_SHARE 0.125
/* Frames at or below this many luma pixels (1920x1088) take no default
 * store ceiling. */
#define Y264_STORE_MAXFREE_PIX (1920 * 1088)

/* Total physical RAM, or 0 if it cannot be determined. Deliberately NOT a
 * free-page count: on macOS most of what vm_stat calls inactive, speculative or
 * purgeable is reclaimable on demand, so gating on free pages would refuse
 * encodes that run fine, and the number moves under you between two runs of the
 * same command. Physical RAM is stable, reproducible, and the figure a user can
 * check; the share above is what keeps the encode off the pager. */
static uint64_t y264_ram(void)
{
#if defined(__APPLE__)
    uint64_t v = 0; size_t sz = sizeof v;
    if (sysctlbyname("hw.memsize", &v, &sz, NULL, 0) == 0) return v;
    return 0;
#else
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) return (uint64_t)pages * (uint64_t)psz;
    return 0;
#endif
}

/* The RAM this process may use: physical, or its cgroup's limit where that is
 * lower. *cgroup says which one it is. */
static uint64_t y264_mem_limit(int *cgroup)
{
    uint64_t ram = y264_ram(), lim = 0;
#if defined(__linux__)
    lim = y264_cgroup_mem("/proc/self/cgroup", "/sys/fs/cgroup");
#endif
    *cgroup = lim && (!ram || lim < ram);
    return *cgroup ? lim : ram;
}

static uint64_t y264_usable_ram(void)
{
    int cgroup;
    return y264_mem_limit(&cgroup);
}

/* Bytes the frame array is allowed to occupy. 0 means no guard, which happens
 * only when the platform will not say how much RAM it has. */
static uint64_t y264_input_budget(int *from_env)
{
    /* a resource limit the user is told to raise, read in every build: it
     * bounds memory and never changes the stream */
    const char *ev = getenv("Y264_MAX_INPUT_MB");
    *from_env = 0;
    if (ev) {
        double mb = atof(ev);
        if (mb > 0) { *from_env = 1; return (uint64_t)(mb * 1048576.0); }
    }
    return (uint64_t)((double)y264_usable_ram() * Y264_INPUT_MEM_SHARE);
}

/* The whole encode's memory budget in bytes: --max-memory, else the same half
 * of RAM the input guard takes. 0 = no budget (RAM unknown). */
static long g_max_mem_mb;                   /* --max-memory MiB, 0 = default */
static uint64_t y264_mem_budget(void)
{
    if (g_max_mem_mb > 0) return (uint64_t)g_max_mem_mb << 20;
    return (uint64_t)((double)y264_usable_ram() * Y264_INPUT_MEM_SHARE);
}

/* What one GOP worker's encoder holds at its peak, as a fixed part plus a
 * number of frame-sized buffers: the lookahead ring (--rc-lookahead frames, or
 * a B run and its anchors when a window is on and shorter), the reference and
 * half-pel planes, mb-tree's per-block arrays and the per-frame decision
 * records. Fitted to peak footprint less the input store,
 * release build: sixteen 1920x818 workers at one frame thread hold 0.50 GiB
 * each and twelve 2160p ones 1.43; one worker with four or more frame threads
 * holds 0.86 GiB at 1080p and 2.96 at 2160p (the wavefront keeps more frames
 * in flight, and the step is the pool engaging, not a per-thread slope). A
 * lone worker at one frame thread reads 0.25 / 0.53 / 1.73 GiB at 720p /
 * 1080p / 2160p, within ~20% of the fit except at 720p, where it runs high. */
static uint64_t y264_worker_mem(uint64_t per_frame, int wide, int lookahead)
{
    long fe = 95 + (wide ? 110 : 0) + (lookahead - 40);
    if (fe < 50) fe = 50;
    return ((uint64_t)288 << 20) + per_frame * (uint64_t)fe;
}

static double y264_gib(uint64_t b) { return (double)b / (1024.0 * 1024.0 * 1024.0); }

/* Sizes here span megabytes to hundreds of gigabytes, and a limit that reads
 * "0.1 GiB" is a limit nobody can check against. Scale the unit. */
static const char *y264_hsize(char *buf, size_t cap, uint64_t bytes)
{
    double gib = y264_gib(bytes);
    if (gib >= 1.0) snprintf(buf, cap, "%.1f GiB", gib);
    else            snprintf(buf, cap, "%.0f MiB", (double)bytes / 1048576.0);
    return buf;
}

/* The two lines every refusal ends with: what the limit is, and what to do. */
static void y264_mem_advice(uint64_t budget, int from_env, uint64_t per_frame,
                            int W, int H)
{
    char lim[32], ph[32];
    int cgroup;
    y264_hsize(lim, sizeof lim, budget);
    y264_hsize(ph, sizeof ph, y264_mem_limit(&cgroup));
    if (from_env)
        fprintf(stderr, "y264:   limit %s (Y264_MAX_INPUT_MB), "
                "%.2f MiB resident per %dx%d frame, so %llu frame(s) fit\n", lim,
                (double)per_frame / 1048576.0, W, H,
                (unsigned long long)(budget / per_frame));
    else
        fprintf(stderr, "y264:   limit %s (%.0f%% of %s %s), "
                "%.2f MiB resident per %dx%d frame, so %llu frame(s) fit\n", lim,
                Y264_INPUT_MEM_SHARE * 100.0, ph, cgroup ? "cgroup limit" : "physical",
                (double)per_frame / 1048576.0, W, H,
                (unsigned long long)(budget / per_frame));
    fprintf(stderr, "y264:   encode a segment with --frames, split the input, "
            "or raise Y264_MAX_INPUT_MB\n");
}

/* Frames still ahead of us in a regular file. Y4M frames are fixed size once the
 * stream header is past, so a seekable input's length IS its frame count and we
 * can refuse before allocating anything. Returns -1 for a pipe or a stream whose
 * length we cannot know, which is the honest answer -- that case is caught by the
 * running check in the read loop instead. Per-frame divisor uses the shortest
 * legal frame header ("FRAME\n"), so a stream with per-frame parameters projects
 * a few frames high out of thousands; the share leaves room for that. */
static long y264_projected_frames(FILE *in, uint64_t frame_stream_bytes)
{
    struct stat st;
    int fd = fileno(in);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    off_t pos = ftello(in);
    if (pos < 0 || st.st_size <= pos || frame_stream_bytes == 0) return -1;
    return (long)((uint64_t)(st.st_size - pos) / frame_stream_bytes);
}

/* The EXACT frame count of a seekable Y4M, or -1 if it cannot be had.
 *
 * This is what keeps streaming from costing anything. Every scheduling decision
 * on this path -- the GOP split, g, k, the frame-weighted and longest-first
 * heuristics -- is a function of the frame count n, and a reader that discovers
 * n only at EOF loses all of them. But a Y4M frame is a fixed-size record once
 * the stream header is past, so for a regular file the LENGTH is the count: read
 * the first FRAME header, seek back, and check that what remains divides by
 * header+payload exactly. When it does, n is known before a byte of pixel data
 * is read and the schedule is the one a buffered path would compute. When it does
 * not (a pipe, or per-frame parameters), the caller falls back to discovering
 * the split as it reads -- see the note in encode_threaded on why that fallback
 * lands on the same schedule anyway.
 *
 * The divisibility check is not a proof that every header is 6 bytes, so the
 * reader also checks each one against *hdr_len and fails loudly on a mismatch
 * rather than encoding a miscounted clip. */
static long y264_exact_frames(FILE *in, uint64_t payload, int *hdr_len)
{
    struct stat st;
    char line[512];
    int fd = fileno(in);
    *hdr_len = -1;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || payload == 0)
        return -1;
    off_t pos = ftello(in);
    if (pos < 0 || st.st_size <= pos) return -1;
    /* Raw input has no header to measure and no header to divide out, so the
 * count is just the length: cleaner than the Y4M case, and exact for the
 * same reason. A trailing partial frame is a truncated file; refuse the
 * count rather than encoding whatever is there. */
    if (g_raw_input) {
        uint64_t span = (uint64_t)(st.st_size - pos);
        if (span % payload) return -1;
        *hdr_len = 0;
        return (long)(span / payload);
    }
    int len = read_line(in, line, sizeof(line));
    if (fseeko(in, pos, SEEK_SET) != 0) return -1;
    if (len < 5 || strncmp(line, "FRAME", 5) != 0) return -1;
    uint64_t rec = (uint64_t)len + 1 + payload;
    uint64_t span = (uint64_t)(st.st_size - pos);
    if (span % rec) return -1;
    *hdr_len = len;
    return (long)(span / rec);
}

/* --- the cut-split pre-scan ------------------------------------------------
 *
 * The cut-aware split needs every cut and every shot's cost before the first
 * GOP can be dispatched, which used to mean reading the whole input into
 * memory and scanning it there: 38 GB for ten minutes of 1080p. From a file it
 * is two reads instead. Pass 1 walks the frames, hands each one's luma to the
 * streamed scan and drops it (the chroma is skipped, not read), keeping one
 * byte per frame; pass 2 rewinds and encodes through the ordinary bounded
 * window with the plan the scan produced. The scan's answer is the whole-input
 * scan's bit for bit, so the stream is the one the whole-input path wrote.
 * Only a pipe, which cannot be read twice, still holds the input, and only up
 * to the memory limit.
 *
 * --scan-out writes pass 1's answer to a file and --scan-in skips pass 1 by
 * reading one back. The file carries what it was computed from (frame count,
 * input geometry, the scan's settings, a hash of three frames' luma) and a
 * reuse that does not match is refused, never applied. */
typedef struct {
    int n;                      /* frames scanned */
    unsigned char *idr;         /* n entries: the scan's IDR map */
    yah264_shot_t *shots;       /* ns entries */
    int ns;
} scan_plan_t;

static void scan_plan_free(scan_plan_t *p)
{
    free(p->idr); free(p->shots);
    memset(p, 0, sizeof *p);
}

static int y264_seekable(FILE *in)
{
    struct stat st;
    int fd = fileno(in);
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ftello(in) >= 0;
}

/* The next frame's header: 1 = positioned on its payload, 0 = clean end of
 * input, -1 = a malformed header (already reported). hdr_len as the reader's. */
static int scan_frame_header(FILE *in, int n, int hdr_len)
{
    if (g_raw_input) {
        int c = fgetc(in);
        if (c == EOF) return 0;
        ungetc(c, in);
        return 1;
    }
    char line[512];
    int len = read_line(in, line, sizeof line);
    if (len == -1) return 0;
    if (len < 0) {
        hdr_fail_report(len, n, sizeof line);
        return -1;
    }
    if (strncmp(line, "FRAME", 5) != 0) {
        fprintf(stderr, "y264: expected FRAME header at frame %ld\n", n + g_seek_frames);
        return -1;
    }
    if (hdr_len >= 0 && len != hdr_len) {
        fprintf(stderr, "y264: frame %ld has a %d-byte FRAME header where frame %ld "
                "had %d\n", n + g_seek_frames, len, g_seek_frames, hdr_len);
        return -1;
    }
    return 1;
}

/* Skip `bytes` of the frame being read. fseeko happily lands past the end, so
 * the end is checked by hand: a truncated last frame is a short read here as
 * it is in the reader. */
static int scan_skip(FILE *in, off_t bytes, off_t fsize)
{
    if (fseeko(in, bytes, SEEK_CUR) != 0) return -1;
    off_t p = ftello(in);
    return p < 0 || p > fsize ? -1 : 0;
}

/* Frame i's luma, with the file left positioned on it. A fixed-size record
 * is one seek; per-frame parameters (hdr_len < 0) walk the headers. */
static int scan_seek_luma(FILE *in, off_t pos0, int i, int hdr_len, uint64_t payload)
{
    if (g_raw_input || hdr_len >= 0) {
        off_t hdr = g_raw_input ? 0 : (off_t)hdr_len + 1;
        return fseeko(in, pos0 + (off_t)i * (hdr + (off_t)payload) + hdr, SEEK_SET);
    }
    if (fseeko(in, pos0, SEEK_SET) != 0) return -1;
    for (int k = 0; ; k++) {
        if (scan_frame_header(in, k, -1) != 1) return -1;
        if (k == i) return 0;
        if (fseeko(in, (off_t)payload, SEEK_CUR) != 0) return -1;
    }
}

/* Frames from pos0 to the end (or max_frames), counted off the headers
 * without reading a plane, for --scan-in on a file whose length does not
 * divide into fixed records. */
static long scan_count_frames(FILE *in, off_t pos0, long max_frames, uint64_t payload)
{
    struct stat st;
    if (fstat(fileno(in), &st) != 0 || fseeko(in, pos0, SEEK_SET) != 0) return -1;
    long n = 0;
    while (max_frames <= 0 || n < max_frames) {
        int h = scan_frame_header(in, (int)n, -1);
        if (h < 0) return -1;
        if (h == 0) break;
        if (scan_skip(in, (off_t)payload, st.st_size) != 0) return -1;
        n++;
    }
    return fseeko(in, pos0, SEEK_SET) == 0 ? n : -1;
}

/* FNV-1a over the on-disk luma of the first, middle and last frames. Cheap
 * (three planes) and enough to tell a different title or a re-cut from the
 * file the scan was made from; the frame count and geometry are checked
 * separately. Leaves the file at pos0. */
static int scan_fingerprint(FILE *in, off_t pos0, int n, int hdr_len, uint64_t payload,
                            uint64_t *fp)
{
    size_t bytes = (size_t)g_in_w * g_in_h * (size_t)g_in_sample_sz;
    int pick[3] = { 0, n / 2, n - 1 };
    uint64_t h = 1469598103934665603ULL;
    unsigned char buf[65536];
    for (int k = 0; k < 3; k++) {
        if (scan_seek_luma(in, pos0, pick[k], hdr_len, payload) != 0) return -1;
        for (size_t left = bytes; left > 0; ) {
            size_t want = left < sizeof buf ? left : sizeof buf;
            if (fread(buf, 1, want, in) != want) return -1;
            for (size_t b = 0; b < want; b++) { h ^= buf[b]; h *= 1099511628211ULL; }
            left -= want;
        }
    }
    *fp = h;
    return fseeko(in, pos0, SEEK_SET);
}

/* Pass 1: the frames from the current position (to EOF or max_frames)
 * through the streamed scan, luma only, a batch at a time so --threads can
 * scan it in parallel. Leaves the file where it started. */
static int scan_pass(const yah264_param_t *param, FILE *in, long max_frames, int nthreads,
                     int hdr_len, scan_plan_t *plan)
{
    int W = g_in_w, H = g_in_h;
    size_t ys = (size_t)W * H, cs = (size_t)(W / g_sub_w) * (H / g_sub_h);
    off_t chroma = (off_t)(2 * cs * (size_t)g_in_sample_sz);
    /* the encoder sees the --crop-rect window, so the scan does too */
    size_t yoff = ((size_t)g_crop_t * W + g_crop_l) * (size_t)g_enc_sample_sz;
    struct stat st;
    off_t pos0 = ftello(in);
    if (pos0 < 0 || fstat(fileno(in), &st) != 0) return -1;
    int batch = nthreads > 1 ? 2 * nthreads : 1;
    if (batch > 64) batch = 64;
    yah264_shotscan_t *ss = g_api->shotscan_open(param, g_api->depth, nthreads, batch);
    void **buf = calloc((size_t)batch, sizeof *buf);
    const void **lp = calloc((size_t)batch, sizeof *lp);
    int *ls = calloc((size_t)batch, sizeof *ls);
    int rc = ss && buf && lp && ls ? 0 : -1;
    for (int i = 0; !rc && i < batch; i++)
        if (!(buf[i] = malloc(ys * (size_t)g_enc_sample_sz))) rc = -1;
    if (rc) fprintf(stderr, "y264: cannot start the pre-scan (out of memory)\n");
    int n = 0, k = 0;
    while (!rc && (max_frames <= 0 || n < max_frames)) {
        int h = scan_frame_header(in, n, hdr_len);
        if (h <= 0) { rc = h; break; }
        unsigned bad = 0;
        int rp = read_plane(in, buf[k], ys, &bad);
        if (rp == RP_OK && scan_skip(in, chroma, st.st_size) != 0) rp = RP_SHORT;
        if (rp != RP_OK) {
            read_fail_report(rp, bad, n);
            rc = -1; break;
        }
        lp[k] = (const uint8_t *)buf[k] + yoff;
        ls[k] = W;
        n++;
        if (++k == batch) {
            rc = g_api->shotscan_push(ss, lp, ls, k);
            k = 0;
        }
    }
    if (!rc && k) rc = g_api->shotscan_push(ss, lp, ls, k);
    memset(plan, 0, sizeof *plan);
    if (!rc && n > 0) {
        plan->n = n;
        plan->idr = xmalloc((size_t)n);
        if (g_api->shotscan_finish(ss) != n ||
            g_api->shotscan_idr(ss, plan->idr, n) < 0 ||
            (plan->ns = g_api->shotscan_shots(ss, NULL, 0)) <= 0 ||
            !(plan->shots = xmalloc((size_t)plan->ns * sizeof *plan->shots)) ||
            g_api->shotscan_shots(ss, plan->shots, plan->ns) != plan->ns) {
            fprintf(stderr, "y264: the pre-scan failed\n");
            rc = -1;
        }
    }
    if (rc) scan_plan_free(plan);
    if (buf) for (int i = 0; i < batch; i++) free(buf[i]);
    free(buf); free(lp); free(ls);
    g_api->shotscan_close(ss);
    if (fseeko(in, pos0, SEEK_SET) != 0) rc = -1;
    return rc;
}

/* The two identity lines a scan file carries besides the frame count and
 * the fingerprint: what was read, and how it was scanned. */
static int scan_identity(const yah264_param_t *param, char *input, size_t icap,
                         char *scan, size_t scap)
{
    const char *cf = g_sub_w == 1 && g_sub_h == 1 ? "444" : g_sub_w == 2 && g_sub_h == 1 ? "422" : "420";
    snprintf(input, icap, "%dx%d chroma=%s sample-bytes=%d crop=%d,%d,%d,%d",
             g_in_w, g_in_h, cf, g_in_sample_sz, g_crop_l, g_crop_t, g_crop_r, g_crop_b);
    return g_api->shotscan_signature(param, scan, (int)scap) < 0 ? -1 : 0;
}

/* the shortest of %.15g and %.17g that reads back as the same double, so
 * --scan-in hands --shot-crf the costs pass 1 computed, to the last bit */
static const char *scan_dbl(char b[32], double v)
{
    snprintf(b, 32, "%.15g", v);
    if (strtod(b, NULL) != v) snprintf(b, 32, "%.17g", v);
    return b;
}

#define SCAN_FILE_MAGIC "yah264-scan"
#define SCAN_FILE_VERSION 1

static int scan_write(const char *path, const yah264_param_t *param,
                      const scan_plan_t *p, uint64_t fp)
{
    char input[256], scan[1024];
    if (scan_identity(param, input, sizeof input, scan, sizeof scan) != 0) return -1;
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "y264: cannot write scan file '%s'\n", path); return -1; }
    int nidr = 0;
    for (int i = 0; i < p->n; i++) nidr += p->idr[i];
    fprintf(f, "%s %d\nframes %d\ninput %s\nscan %s\nfingerprint %016llx\nidr %d\n",
            SCAN_FILE_MAGIC, SCAN_FILE_VERSION, p->n, input, scan,
            (unsigned long long)fp, nidr);
    for (int i = 0, m = 0; i < p->n; i++)
        if (p->idr[i]) fprintf(f, "%d%s", i, ++m % 16 == 0 || m == nidr ? "\n" : " ");
    fprintf(f, "shots %d\n", p->ns);
    for (int k = 0; k < p->ns; k++) {
        const yah264_shot_t *s = &p->shots[k];
        char d[4][32];
        fprintf(f, "%d %d %s %s %s %s\n", s->first, s->last,
                scan_dbl(d[0], s->icost_mean), scan_dbl(d[1], s->icost_peak),
                scan_dbl(d[2], s->pcost_mean), scan_dbl(d[3], s->ratio));
    }
    fprintf(f, "end\n");
    if (fclose(f) != 0) {
        fprintf(stderr, "y264: error writing scan file '%s'\n", path);
        return -1;
    }
    return 0;
}

/* One "key value" line; the value is the rest of the line. */
static int scan_line(FILE *f, const char *key, char *val, size_t cap)
{
    char ln[2048];
    if (!fgets(ln, sizeof ln, f)) return -1;
    size_t kl = strlen(key), l = strlen(ln);
    while (l && (ln[l - 1] == '\n' || ln[l - 1] == '\r')) ln[--l] = '\0';
    if (strncmp(ln, key, kl) != 0 || ln[kl] != ' ') return -1;
    snprintf(val, cap, "%s", ln + kl + 1);
    return 0;
}

/* Read a scan file for this encode, refusing it unless every identity line
 * matches. n is this encode's frame count. Returns 0, or -1 with the reason
 * printed. Leaves the input at pos0. */
static int scan_read(const char *path, const yah264_param_t *param, FILE *in, off_t pos0,
                     int n, int hdr_len, uint64_t payload, scan_plan_t *p)
{
    memset(p, 0, sizeof *p);
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "y264: cannot read scan file '%s'\n", path); return -1; }
    char v[2048], input[256], scan[1024];
    int rc = -1;
    if (scan_identity(param, input, sizeof input, scan, sizeof scan) != 0) goto out;
    char magic[64]; int ver = 0;
    if (!fgets(v, sizeof v, f) || sscanf(v, "%63s %d", magic, &ver) != 2 ||
        strcmp(magic, SCAN_FILE_MAGIC) != 0) {
        fprintf(stderr, "y264: --scan-in: '%s' is not a yah264 scan file\n", path);
        goto out;
    }
    if (ver != SCAN_FILE_VERSION) {
        fprintf(stderr, "y264: --scan-in: '%s' is scan file version %d; this build reads "
                "version %d. Rescan with --scan-out\n", path, ver, SCAN_FILE_VERSION);
        goto out;
    }
    if (scan_line(f, "frames", v, sizeof v) != 0) goto bad;
    if (atoi(v) != n) {
        fprintf(stderr, "y264: --scan-in: the scan covers %d frame(s) and this encode "
                "has %d; refusing it. Rescan with --scan-out\n", atoi(v), n);
        goto out;
    }
    if (scan_line(f, "input", v, sizeof v) != 0) goto bad;
    if (strcmp(v, input) != 0) {
        fprintf(stderr, "y264: --scan-in: the scan was made from a different input "
                "shape; refusing it\ny264:   scan file: %s\ny264:   this input: %s\n",
                v, input);
        goto out;
    }
    if (scan_line(f, "scan", v, sizeof v) != 0) goto bad;
    if (strcmp(v, scan) != 0) {
        fprintf(stderr, "y264: --scan-in: the scan was made with different scan "
                "settings; refusing it\ny264:   scan file:   %s\ny264:   this encode: %s\n",
                v, scan);
        goto out;
    }
    if (scan_line(f, "fingerprint", v, sizeof v) != 0) goto bad;
    uint64_t want = strtoull(v, NULL, 16), got = 0;
    if (scan_fingerprint(in, pos0, n, hdr_len, payload, &got) != 0) {
        fprintf(stderr, "y264: --scan-in: cannot read the input to check it against the scan\n");
        goto out;
    }
    if (got != want) {
        fprintf(stderr, "y264: --scan-in: the input's pictures do not match the ones the "
                "scan was made from (fingerprint %016llx, scan file %016llx); refusing it\n",
                (unsigned long long)got, (unsigned long long)want);
        goto out;
    }
    int nidr = 0;
    if (scan_line(f, "idr", v, sizeof v) != 0 || (nidr = atoi(v)) < 1 || nidr > n) goto bad;
    p->n = n;
    if (!(p->idr = calloc((size_t)n, 1))) goto out;
    for (int m = 0, last = -1; m < nidr; m++) {
        int i;
        if (fscanf(f, "%d", &i) != 1 || i <= last || i >= n) goto bad;
        p->idr[i] = 1; last = i;
    }
    if (!p->idr[0]) goto bad;
    if (fscanf(f, " shots %d", &p->ns) != 1 || p->ns < 1 || p->ns > n) goto bad;
    if (!(p->shots = calloc((size_t)p->ns, sizeof *p->shots))) goto out;
    for (int k = 0; k < p->ns; k++) {
        yah264_shot_t *s = &p->shots[k];
        if (fscanf(f, "%d %d %lf %lf %lf %lf", &s->first, &s->last, &s->icost_mean,
                   &s->icost_peak, &s->pcost_mean, &s->ratio) != 6 ||
            s->first != (k ? p->shots[k - 1].last + 1 : 0) || s->last < s->first)
            goto bad;
    }
    if (p->shots[p->ns - 1].last != n - 1 || fscanf(f, " %63s", magic) != 1 ||
        strcmp(magic, "end") != 0)
        goto bad;
    rc = 0;
    goto out;
bad:
    fprintf(stderr, "y264: --scan-in: '%s' is malformed or truncated\n", path);
out:
    fclose(f);
    if (rc) scan_plan_free(p);
    return rc;
}

/* The scan's answer turned into the GOP table: the shot CRFs (--shot-crf),
 * the open-GOP reduction to cuts only, the shot table on stderr, and the IDRs
 * the plan and the frame file force. shots may be NULL (ns < 0) when none of
 * the options that read them is on. idr is modified. Returns the GOP count. */
static int scan_apply(gop_job_t *job, const yah264_param_t *param, int n,
                      unsigned char *idr, const yah264_shot_t *shots, int ns)
{
    int nidr = 0;
    for (int i = 0; i < n; i++) nidr += idr[i];
    if (ns >= 0 && g_shot_crf && param->rc.method == YAH264_RC_CRF) {
        /* S2: per-shot CRF. The CRF rate curve at shot
 * granularity: qp = crf + 6(1-qcomp) log2(C_shot / C_title), C the
 * shot's mean inter cost (its frames' actual price), clamped, shots
 * shorter than min-shot merged into their predecessor. A GOP takes
 * its shot's CRF; a shot over several GOPs shares one. */
        double crf0 = param->rc.rf;
        double qcomp = 0.6, clamp = 4.0;
        int minshot = 24;
        double ctitle = 0; long nf = 0;
        for (int k = 0; k < ns; k++) { int L = shots[k].last - shots[k].first + 1; ctitle += shots[k].pcost_mean * L; nf += L; }
        ctitle = nf ? ctitle / nf : 1.0;
        double *soff = xcalloc((size_t)ns, sizeof *soff);
        for (int k = 0; k < ns; k++) {
            double c = shots[k].pcost_mean > 0 ? shots[k].pcost_mean : ctitle;
            double off = 6.0 * (1.0 - qcomp) * log2(c / ctitle);
            if (off > clamp) off = clamp; else if (off < -clamp) off = -clamp;
            int L = shots[k].last - shots[k].first + 1;
            if (L < minshot && k > 0) off = soff[k - 1];
            soff[k] = off;
        }
        job->gop_rf = xcalloc((size_t)n, sizeof *job->gop_rf);   /* per frame here, per GOP below */
        for (int k = 0; k < ns; k++)
            for (int f = shots[k].first; f <= shots[k].last; f++) job->gop_rf[f] = crf0 + soff[k];
        if (g_shot_table)
            for (int k = 0; k < ns; k++) fprintf(stderr, "y264: shot %d frames %d-%d: CRF %+.2f -> %.2f\n", k, shots[k].first, shots[k].last, soff[k], crf0 + soff[k]);
        free(soff);
    }
    if (ns >= 0 && g_open_gop) {
        /* Keep the cuts, drop the cadence. Every remaining boundary
 * opens an instance whose first picture is an IDR, and the
 * keyframes between them are the recovery points. */
        memset(idr, 0, (size_t)n);
        for (int k = 0; k < ns; k++) idr[shots[k].first] = 1;
        nidr = ns;
    }
    if (ns >= 0 && g_shot_table) {
        fprintf(stderr, "y264: shot table (%d shots): [\n", ns);
        for (int k = 0; k < ns; k++)
            fprintf(stderr, "  {\"shot\": %d, \"first\": %d, \"last\": %d, \"frames\": %d, \"icost_mean\": %.0f, \"icost_peak\": %.0f, \"pcost_mean\": %.0f, \"ratio\": %.3f}%s\n",
                    k, shots[k].first, shots[k].last, shots[k].last - shots[k].first + 1,
                    shots[k].icost_mean, shots[k].icost_peak, shots[k].pcost_mean, shots[k].ratio, k + 1 < ns ? "," : "");
        fprintf(stderr, "]\n");
    }
    for (int z = 0; z < g_nzones; z++)          /* the plan's forced IDRs split GOPs too */
        if ((g_zones[z].flags & YAH264_ZONE_IDR) && g_zones[z].first > 0 && g_zones[z].first < n && !idr[g_zones[z].first]) {
            idr[g_zones[z].first] = 1; nidr++;
        }
    for (int z = 0; z < g_nforces; z++)        /* and so do the frame file's */
        if (g_forces[z].type == YAH264_FORCE_IDR && g_forces[z].disp > 0 &&
            g_forces[z].disp < n && !idr[g_forces[z].disp]) {
            idr[g_forces[z].disp] = 1; nidr++;
        }
    int keyint = job->keyint, n_gops = (n + keyint - 1) / keyint;
    free(job->gop_start);
    if (nidr > 0) {
        job->gop_start = xmalloc((size_t)(nidr + 1) * sizeof(int));
        int m = 0;
        /* a two-pass takes its keys a segment of TP_SEG_MIN frames or more at
         * a time, the ones inside forced where the map has them */
        int seg = !g_open_gop && job->tp_vbv;
        for (int i = 0; i < n; i++)
            if (idr[i] && (!seg || m == 0 || i - job->gop_start[m - 1] >= TP_SEG_MIN))
                job->gop_start[m++] = i;
        job->gop_start[m] = n;
        n_gops = m;
        if (seg && m < nidr) {
            free(job->tp_keys);
            job->tp_keys = xmalloc((size_t)n);
            memcpy(job->tp_keys, idr, (size_t)n);
        }
    } else {
        job->gop_start = xmalloc((size_t)(n_gops + 1) * sizeof(int));
        for (int i = 0; i < n_gops; i++) job->gop_start[i] = i * keyint;
        job->gop_start[n_gops] = n;
    }
    if (job->gop_rf) {                     /* per-frame -> per-GOP (the GOP's first frame's shot) */
        double *g_rf = xcalloc((size_t)n_gops, sizeof *g_rf);
        for (int g = 0; g < n_gops; g++) g_rf[g] = job->gop_rf[job->gop_start[g]];
        free(job->gop_rf); job->gop_rf = g_rf;
    }
    job->gop_data = xcalloc((size_t)n_gops, sizeof(uint8_t *));
    job->gop_size = xcalloc((size_t)n_gops, sizeof(size_t));
    job->gop_done = xcalloc((size_t)n_gops, 1);
    job->gop_fst = job->want_fst ? xcalloc((size_t)n_gops, sizeof(char *)) : NULL;
    job->gops_cap = n_gops;
    job_rc_alloc(job, n_gops);
    job->n_gops = n_gops;
    return n_gops;
}

/* Longest-first, but only within consecutive runs of GOPs spanning at most
 * `horizon` frames, the runs in display order. Over a whole title the sort
 * hands the first workers GOPs scattered from one end to the other, and the
 * reader, which reads in order, has to hold every frame in between: 7877
 * frames (17.7 GiB) of a ten-minute 1080p title cut into 144 GOPs, against
 * 2008 for the same title's plain split. The caller's horizon is half the
 * (--threads + 1) x --keyint window: on that title it held 2390 frames (3569
 * at the full window) and ran in 30 s against 49 s for the whole-title sort,
 * the stream unchanged. The poles still start first among the GOPs they are
 * coded alongside, and a clip no longer than the horizon keeps the whole-clip
 * order exactly. Scheduling only: each GOP's bytes come from its own encoder
 * and are written in GOP order. */
static void gop_order_horizon(int *order, const int *gstart, int n_gops, long horizon)
{
    gop_len_t *ord = malloc((size_t)n_gops * sizeof(*ord));
    if (!ord) return;
    for (int a = 0, m = 0; a < n_gops; ) {
        int b = a + 1;
        while (b < n_gops && gstart[b + 1] - gstart[a] <= horizon) b++;
        for (int i = a; i < b; i++) { ord[i - a].len = gstart[i + 1] - gstart[i]; ord[i - a].idx = i; }
        qsort(ord, (size_t)(b - a), sizeof(*ord), gop_len_cmp);
        for (int i = 0; i < b - a; i++) order[m++] = ord[i].idx;
        a = b;
    }
    free(ord);
}

/* Stream a Y4M through a bounded window, encoding GOPs in parallel across
 * `nthreads` cores and writing the stream in order. Returns 0 on success. */
/* encode_threaded's "this shape is not mine" return, handled by its one caller
 * before a frame has been read. Not an error and not a frame count, so any
 * value outside both is free; -2 keeps -1 meaning failure. */
#define Y264_GO_SERIAL (-2)

/* first_mb_in_slice of the slice whose header byte is p[0]: its first ue(v),
 * read past any emulation-prevention byte */
static unsigned slice_first_mb(const uint8_t *p, size_t n)
{
    uint8_t rb[8];
    size_t k = 0;
    int zeros = 0;
    for (size_t i = 1; i < n && k < sizeof rb; i++) {
        if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        rb[k++] = p[i];
    }
    unsigned pos = 0, lz = 0, v = 0;
    while (pos < 8 * k && !((rb[pos >> 3] >> (7 - (pos & 7))) & 1)) { lz++; pos++; }
    pos++;
    for (unsigned j = 0; j < lz && pos < 8 * k; j++, pos++)
        v = (v << 1) | ((rb[pos >> 3] >> (7 - (pos & 7))) & 1);
    return (1u << lz) - 1 + v;
}

/* one access unit off the buffer a decoder holds, which starts over from
 * empty after an underflow */
static void vbv_walk_au(gop_job_t *job)
{
    double f = job->vw_fill + job->vw_rate;
    if (f > job->vw_size) f = job->vw_size;
    f -= job->vw_au;
    if (f < 0.0) { job->vw_under++; f = 0.0; }
    job->vw_fill = f;
    job->vw_au = 0.0;
    job->vw_vcl = 0;
}

/* the buffer over one GOP's bytes, grouped into access units as 7.4.1.2.3
 * has them (and scripts/vbv_check.py counts them): a unit opens at an
 * AUD/SPS/PPS/SEI or at a slice with first_mb_in_slice 0 that follows a
 * slice, so the NALs before a picture are its own and its slices are one
 * picture; filler stays with the picture before it. The open unit carries
 * over to the next GOP's bytes and closes at the end of the stream. A VBV
 * pass 2's GOPs each count against their own model, which a GOP joining at
 * its planned level over-reads when the one before fell short of it */
static void vbv_walk(gop_job_t *job, const uint8_t *buf, size_t sz)
{
    size_t i = 0, last = 0;
    int have = 0;
    for (;;) {
        size_t at = sz, hdr = sz;
        for (; i + 3 < sz; i++)
            if (buf[i] == 0 && buf[i + 1] == 0 && (buf[i + 2] == 1
                || (i + 4 < sz && buf[i + 2] == 0 && buf[i + 3] == 1))) {
                at = i;
                hdr = i + (buf[i + 2] == 1 ? 3 : 4);
                i = hdr;
                break;
            }
        if (have)
            job->vw_au += 8.0 * (double)(at - last);
        if (hdr >= sz)
            break;
        int t = buf[hdr] & 0x1f;
        int opens = 0;
        if (t == 1 || t == 5)
            opens = job->vw_vcl && slice_first_mb(buf + hdr, sz - hdr) == 0;
        else if (t == 6 || t == 7 || t == 8 || t == 9 || (t >= 14 && t <= 18))
            opens = job->vw_vcl;
        if (opens)
            vbv_walk_au(job);
        if (t == 1 || t == 5)
            job->vw_vcl = 1;
        last = at;
        have = 1;
    }
}

/* one finished GOP to the output, its --segment-out file and its
 * --frame-stats lines; frees buf */
static void gop_emit(gop_job_t *job, FILE *out, int idx, uint8_t *buf, size_t sz, int *wr_err)
{
    if (job->vw_on && buf && sz)
        vbv_walk(job, buf, sz);
    if (buf && sz && fwrite(buf, 1, sz, out) != sz) {
        fprintf(stderr, "y264: error writing the output stream\n");
        *wr_err = 1;
    }
    if (g_segment_out && buf && sz) {               /* one file per GOP, the segment-aligned output */
        char path[1024]; const char *pc = strstr(g_segment_out, "%d");
        if (pc) snprintf(path, sizeof path, "%.*s%d%s", (int)(pc - g_segment_out), g_segment_out, idx, pc + 2);
        else    snprintf(path, sizeof path, "%s.%d", g_segment_out, idx);
        FILE *sf = fopen(path, "wb");
        if (!sf || fwrite(buf, 1, sz, sf) != sz) { fprintf(stderr, "y264: cannot write segment %s\n", path); *wr_err = 1; }
        if (sf) fclose(sf);
    }
    if (job->gop_fst && job->gop_fst[idx]) {
        FILE *ff = fopen(g_frame_stats, idx ? "a" : "w");
        if (ff) { fputs(job->gop_fst[idx], ff); fclose(ff); }
        free(job->gop_fst[idx]); job->gop_fst[idx] = NULL;
    }
    free(buf);
}

/* Split a budget of nthreads over the GOPs. */
typedef struct {
    int n_gops, n, gstart_known, wfcap, early, store_cap, seek_rd, keyint, la;
    const int *gstart;
    uint64_t per_frame, mem_budget;
} gop_plan_in_t;

typedef struct {
    int g, k, mem_g, g0;
    uint64_t mem_est;
    int *kw;            /* g == n_gops with ragged GOPs: worker (and GOP) i's share */
    int *qk, *qorder;   /* more GOPs than workers: GOP i's share, and the hand-out order */
} gop_plan_t;

static void gop_plan(int nthreads, const gop_plan_in_t *in, gop_plan_t *pl)
{
    int n_gops = in->n_gops, n = in->n, gstart_known = in->gstart_known;
    int wfcap = in->wfcap, early = in->early, store_cap = in->store_cap, keyint = in->keyint;
    const int *gstart = in->gstart;
    uint64_t per_frame = in->per_frame;
    memset(pl, 0, sizeof *pl);
    /* Budget split: g GOP-workers x k in-frame (row-wavefront) threads. GOP
 * parallelism is capped at the GOP count, so the wavefront fills the cores
 * GOP-parallel can't (e.g. a 2-GOP clip on 8 threads = 2 x 4 instead of 2). */
    int g = nthreads < n_gops ? nthreads : n_gops;
    if (g < 1) g = 1;
    int k = (nthreads + g - 1) / g;                 /* in-frame threads per GOP-worker */
    /* DIAG (not a feature): force the split so the (g,k) landscape can be swept
 * on a clip whose GOP count exceeds the thread count, where the rule above
 * pins k at 1. NOT bitstream-neutral: a GOP's bits depend on its frame-thread
 * share (500 frames of meridian_1080p, one worker, k = 1 / 2 / 3: three
 * different md5s, measured 2026-09-26), so a forced k moves the bytes. */
    if (y264_env("Y264_GOP_FORCE_G")) {
        int fg = atoi(y264_env("Y264_GOP_FORCE_G"));
        if (fg > 0) g = fg < n_gops ? fg : n_gops;
    }
    /* A forced k is the share every worker gets: the per-GOP sizing below
     * (the ragged-GOP redistribution and the queued longest-first shares)
     * would otherwise replace it -- with fewer workers than GOPs every GOP got
     * ceil(len * nthreads / total), 2 on a 12-GOP 1080p segment at --threads 0,
     * whatever K asked for. */
    int force_k = 0;
    if (y264_env("Y264_GOP_FORCE_K")) {
        int fk = atoi(y264_env("Y264_GOP_FORCE_K"));
        if (fk > 0) { k = fk; force_k = 1; }
    }
    /* Size the GOP concurrency to the memory budget (--max-memory, else half
 * of physical RAM). Every GOP worker is a whole encoder, so the workers, not
 * the input, are what an encode holds once the input store is bounded, and
 * the default worker count follows the cores rather than the RAM: sixteen
 * 2160p workers want ~27 GiB, which a 64 GiB box takes and a 16 GiB laptop
 * does not. Fewer GOPs in flight, each with a wider wavefront, keeps the
 * thread budget; where the budget does not bind nothing changes. Under early
 * dispatch with a store ceiling the ceiling already bounds how many GOPs
 * run at once, so only that many are priced. */
    int mem_g = 0;
    if (in->mem_budget && per_frame && g > 1 && !force_k && !y264_env("Y264_GOP_FORCE_G")) {
        int la = in->la;
        long ra = STREAM_READAHEAD;
        long conc_cap = early && store_cap < INT_MAX ? store_cap / keyint + 1 : LONG_MAX;
        int g0 = g;
        uint64_t est = 0;
        for (; g >= 1; g--) {
            int kk = (nthreads + g - 1) / g;
            long conc = g < conc_cap ? g : conc_cap;
            uint64_t st = in->seek_rd ? (uint64_t)(g + 2) * (uint64_t)ra
                        : store_cap < INT_MAX ? (uint64_t)store_cap
                        : (uint64_t)(g + 1) * (uint64_t)ra;
            est = (uint64_t)conc * y264_worker_mem(per_frame, kk > 1 || early, la) +
                  st * per_frame;
            if (est <= in->mem_budget || g == 1) break;
        }
        if (g < g0) {
            mem_g = g;
            k = (nthreads + g - 1) / g;
            pl->g0 = g0;
            pl->mem_est = est;
        }
    }

    /* When GOP-parallelism is NOT thread-capped (g == n_gops) every worker owns
 * exactly one GOP, so the pull queue balances nothing -- and a trailing
 * partial GOP then gets an equal thread share it cannot use, while the
 * worker holding a full GOP runs the critical path on a fraction of the
 * machine. Size each worker's wavefront to the frames it will actually
 * code instead (greedy: hand the next thread to the worker with the worst
 * frames-per-thread). The budget REDISTRIBUTED is the one the uniform rule
 * would have handed out, g*k, not nthreads: when g does not divide nthreads
 * the uniform rule oversubscribes, and that oversubscription is load-bearing
 * (a wavefront's gate/ramp gaps let a sleeping worker free its core, the
 * documented staircase result) -- shrinking it to nthreads measured 0.89x on
 * an 8-GOP clip. NOT byte-identical: a GOP's bits depend on its share (see
 * Y264_GOP_FORCE_K above), so this split and the uniform one write different
 * streams, each deterministic.
 *
 * The greedy skips a worker already at the wavefront cap, so the budget
 * flows to workers that can still spend it instead of piling onto the
 * longest GOP past the point its grid can feed. That budget is still the
 * uniform rule's g*k, for the oversubscription reason above -- the cap only
 * REDIRECTS threads, it never shrinks the total handed out, and the leftover
 * when every worker is saturated is unspendable anyway (the encoder would
 * refuse it). */
    int *kw = NULL;
    /* Weight by the frames each worker actually owns whenever the GOPs are not
 * all the same length. Arithmetically that is exactly `n % keyint != 0`; a
 * cut-aware split makes it the common case rather than the trailing-partial
 * one. */
    int ragged = 0;
    for (int i = 1; gstart_known && i < n_gops; i++)
        if (gstart[i + 1] - gstart[i] != gstart[1] - gstart[0]) { ragged = 1; break; }
    int uneven = !force_k && gstart_known && g > 1 && g == n_gops && ragged;
    if (uneven) {
        int *len = xmalloc((size_t)g * sizeof(int));
        kw = xmalloc((size_t)g * sizeof(int));
        for (int i = 0; i < g; i++) {
            len[i] = gstart[i + 1] - gstart[i];     /* worker i owns GOP i */
            kw[i] = 1;
        }
        for (int left = g * k - g; left > 0; left--) {
            int b = -1;                             /* worst frames-per-thread */
            for (int w = 0; w < g; w++) {
                if (kw[w] >= wfcap) continue;       /* its grid is already full */
                if (b < 0 || (long)len[w] * kw[b] > (long)len[b] * kw[w]) b = w;
            }
            if (b < 0) break;                       /* every worker at its knee */
            kw[b]++;
        }
        k = kw[0];                                  /* the critical GOP's share */
        free(len);
    }

    /* The other side of that test: MORE GOPs than workers, which a cut-aware
 * split makes ordinary (cuts do not arrive one per core). Here g == nthreads,
 * so k = ceil(nthreads/g) collapses to exactly 1 and every GOP is coded by a
 * lone serial encoder -- including the longest, which IS the wall. On a 25-GOP
 * 720p clip built as one 250-frame shot against 24 of 25 frames, t18 measured
 * 11.07 s, and the pole alone at one thread is 10.22 s of it: the other 71% of
 * the frames finish inside the pole and 14 of 18 cores idle (CPU/wall 3.8x,
 * against 13.9x for the arithmetic split of the same clip).
 *
 * Two scheduling-only measures answer that, and neither touches the
 * g == n_gops path above:
 *
 * - Hand the queue out longest-first. A straggler cannot recruit a sibling's
 * thread once it is already running, so the only cheap defence is to start
 * it first; display order is otherwise free to schedule the long pole last.
 *
 * - Size the wavefront to the GOP rather than to the worker. The worker opens
 * a fresh encoder per GOP, so this is free, and a 250-frame GOP and a
 * 25-frame one plainly do not want the same width. The share that stops GOP
 * i being the floor is the one that finishes it inside the throughput bound
 * total/nthreads -- i.e. len_i * nthreads / total -- which needs no constant
 * of its own. On the pole that is 6 threads, and 6 threads codes it in
 * 2.38 s against a 2.43 s bound, so the pole lands exactly on the bound.
 *
 * A minimum share under that formula is REJECTED by measurement. The theory
 * is that a lone GOP still stalls on its own gates, ramps and drain, so a
 * share of 1 leaves nothing to cover them -- and the oversubscription note above
 * says exactly that. Swept at t18 (best of 3, ms, floor applied after the
 * formula):
 *
 * floor 1 2 3 4 6
 * uneven_720p 3444 4102 3951 5098 5085
 * sintel_720p 2739 2875 3001 2569 2673
 *
 * uneven_720p wants no floor at all, and not marginally: a floor is threads
 * handed to 24 short GOPs that cannot use them, taken from the pole that can.
 * sintel_720p does not order its column at all -- 1 beats 2 beats 3, then 4
 * beats all three -- and a knob whose response is not monotonic is not being
 * measured on this box (an identical-arms null reads 1.013x on medians with a
 * 38% spread between the fastest and slowest of 14 runs). So sintel cannot pay
 * for the constant either, and uneven actively refuses it: no floor.
 * The per-GOP share moves that GOP's
 * bits (see Y264_GOP_FORCE_K above), but it is a function of the GOP table
 * alone, and the output is written in GOP order however the queue ran, so
 * the stream stays deterministic. */
    int *qk = NULL, *qorder = NULL;
    /* Skipped when the count is still being discovered, and skipping it costs
 * nothing there: that branch is reached only with n_gops > nthreads, where
 * ceil(len*nthreads/n) is 1 for every GOP and the sort is the identity, so
 * the flat queue below IS this schedule. */
    int queued = !force_k && gstart_known && g > 1 && g < n_gops;
    if (queued) {
        gop_len_t *ord = xmalloc((size_t)n_gops * sizeof(*ord));
        qk = xmalloc((size_t)n_gops * sizeof(int));
        qorder = xmalloc((size_t)n_gops * sizeof(int));
        for (int i = 0; i < n_gops; i++) {
            int len = gstart[i + 1] - gstart[i];
            long want = ((long)len * nthreads + n - 1) / n;      /* ceil */
            /* with the workers cut to the memory budget, a share of one
             * would leave cores no worker can use */
            if (mem_g && want < k) want = k;
            if (want < 1) want = 1;
            if (want > wfcap) want = wfcap;
            qk[i] = (int)want;
            ord[i].len = len; ord[i].idx = i;
        }
        qsort(ord, (size_t)n_gops, sizeof(*ord), gop_len_cmp);
        for (int i = 0; i < n_gops; i++) qorder[i] = ord[i].idx;
        k = qk[qorder[0]];                          /* the longest GOP's share */
        free(ord);
    }
    pl->g = g; pl->k = k; pl->mem_g = mem_g;
    pl->kw = kw; pl->qk = qk; pl->qorder = qorder;
}


static int encode_threaded(const yah264_param_t *param, FILE *in, FILE *out,
                           long max_frames, int nthreads)
{
    /* The INPUT geometry, which is what a frame on disk occupies and what the
 * window is sized in. It equals param->width/height unless --crop-rect
 * makes the coded picture smaller than the one being read. */
    int W = g_in_w, H = g_in_h;
    /* g_sub_w/g_sub_h come from the Y4M C tag, the same source the serial path
 * and the recon dumper read. A 4:2:0-only store here is what would keep
 * 4:2:2 and 4:4:4 off the threaded path -- a CLI-side limit, since the
 * encoder codes all three formats. */
    size_t y_size = (size_t)W * H,
           c_size = (size_t)(W / g_sub_w) * (H / g_sub_h);
    int keyint = param->keyint > 0 ? param->keyint : 1;
    /* a two-pass under a VBV splits short GOPs into segments of several, one
     * encoder each, keyframes inside on the --keyint grid: every segment start
     * is a join and a pass 1 started cold. an open GOP is one instance */
    int tp_grid = 0;
    /* read once, before a pass 3's priming open rewrites the file */
    int tp_vbv = tp_split_vbv(param);
    if (keyint > 1 && keyint < TP_SEG_MIN && !g_open_gop && tp_vbv) {
        tp_grid = keyint;
        keyint *= (TP_SEG_MIN + keyint - 1) / keyint;
    }

    /* `payload` is what a frame occupies ON DISK, which is what the file length
 * divides by; `per_frame` is what it costs in memory, which is what the
 * limit compares. */
    uint64_t payload = (uint64_t)(y_size + 2 * c_size) * (uint64_t)g_in_sample_sz;
    /* What a frame costs in MEMORY is the ENCODER's width, which is wider
     * than the disk's under --output-depth 10 on 8-bit input. */
    uint64_t per_frame = (uint64_t)(y_size + 2 * c_size) * (uint64_t)g_enc_sample_sz;
    /* On a pipe the cut-aware split reads the clip whole (a pipe cannot be
 * read twice), and the whole-input pre-scan builds a SECOND whole-clip array:
 * half-resolution luma (w*h/4 samples) plus one int32 intra cost per
 * macroblock, both resident for every frame at once. That is 18% of the
 * payload by arithmetic and measured +242 MiB of peak RSS on 1253 frames of
 * 720p (2058 -> 2300 MB), i.e. +14% of the array. Price it in there. From a
 * file none of this is resident: see scan_pass. */
    int cut_split = (g_cut_split || g_plan_idr || g_force_idr) && keyint > 1;
    /* From a file the pre-scan is a pass of its own (scan_pass) and the encode
     * streams; only a pipe still reads the input whole. */
    int whole = cut_split && !y264_seekable(in);
    if ((g_scan_in || g_scan_out) && !cut_split) {
        fprintf(stderr, "y264: --scan-in and --scan-out go with --cut-split or "
                "--shot-crf (and a --keyint above 1)\n");
        return 1;
    }
    if ((g_scan_in || g_scan_out) && whole) {
        fprintf(stderr, "y264: --scan-in and --scan-out need the input to be a "
                "file, not a pipe\n");
        return 1;
    }
    if (whole)
        per_frame += (uint64_t)((double)per_frame * 0.18);
    int budget_from_env = 0;
    uint64_t budget = y264_input_budget(&budget_from_env);

    /* The frame count, read off the file length rather than by reading frames.
 * Everything the schedule depends on is a function of it. */
    int hdr_len = -1;
    long nknown = y264_exact_frames(in, payload, &hdr_len);
    if (nknown > 0 && max_frames > 0 && nknown > max_frames) nknown = max_frames;
    /* frame indices are ints from here on, and a count past one (a sparse
     * or hand-made file) would wrap in them */
    if (nknown > INT_MAX) {
        if (max_frames > 0)
            fprintf(stderr, "y264: --frames %ld is more than the %d frames one encode "
                    "takes\n", (long)max_frames, INT_MAX);
        else
            fprintf(stderr, "y264: the input's length implies %ld frames, more than the %d "
                    "one encode takes; give --frames\n", nknown, INT_MAX);
        return 1;
    }

    /* --open-gop is one instance for the whole encode, so the GOP table is
 * {0, n} and nothing here works without n. Without a length (a pipe) the
 * table would have to be a sentinel the worker discovers at EOF, which
 * takes the window sizing, the two-pass split and the stats array with it;
 * the serial streaming path already encodes exactly that shape, so hand it
 * over instead. Nothing has been read yet -- y264_exact_frames restores the
 * position it probed from -- so the handover costs no frames. */
    if (g_open_gop && nknown <= 0 && !cut_split)
        return Y264_GO_SERIAL;
    /* Named here rather than at the call, so the handover above does not print
 * it twice -- once for the path it declined and once for the serial path
 * that takes over. Nothing has been printed before this point. */
    LOGF(LOG_INFO, "y264: cpu features: %s\n", g_api->cpu_features());
    g_gop_trace = y264_env("Y264_GOP_TRACE") && atoi(y264_env("Y264_GOP_TRACE"));
    if (g_gop_trace) clock_gettime(CLOCK_MONOTONIC, &g_gop_trace_t0);

    /* Pass 1, or its saved answer. With the frame count in hand from here on,
     * the rest is the ordinary known-length encode on the scan's GOP table. */
    scan_plan_t plan;
    memset(&plan, 0, sizeof plan);
    if (cut_split && !whole) {
        off_t pos0 = ftello(in);
        int hl = nknown > 0 ? hdr_len : -1;
        if (g_scan_in) {
            long nin = nknown >= 0 ? nknown : scan_count_frames(in, pos0, max_frames, payload);
            if (nin < 0) {
                fprintf(stderr, "y264: --scan-in: cannot count the input's frames\n");
                return 1;
            }
            if (scan_read(g_scan_in, param, in, pos0, (int)nin, hl, payload, &plan) != 0)
                return 1;
        } else {
            if (scan_pass(param, in, max_frames, nthreads, hl, &plan) != 0)
                return 1;
            uint64_t fp = 0;
            if (g_scan_out && plan.n > 0 &&
                (scan_fingerprint(in, pos0, plan.n, hl, payload, &fp) != 0 ||
                 scan_write(g_scan_out, param, &plan, fp) != 0)) {
                scan_plan_free(&plan);
                return 1;
            }
        }
        if (plan.n == 0) return 0;              /* nothing to encode */
        nknown = plan.n;
    }

    /* The WORST CASE the window can reach, which is what the refusal below has
 * to price: g GOPs of at most keyint frames in flight plus one of
 * read-ahead, g at most nthreads. The steady state is far below it -- a
 * worker retires each frame as it feeds it, so what is resident is
 * read-ahead, not slices (job.window is narrowed to that once g is known,
 * below). The valve in the reader means the difference is a budget and not
 * a bound, so the refusal keeps quoting the worst case. */
    long need = (long)(nthreads + 1) * keyint;
    if (nknown > 0 && nknown < need) need = nknown;
    int win_forced = 0;
    if (getenv("Y264_STREAM_WINDOW")) {         /* a memory bound, read in every build */
        long w = atol(getenv("Y264_STREAM_WINDOW"));
        if (w > 0) { need = w; win_forced = 1; }
                                        /* no 2*keyint floor: a worker consumes
 * one frame at a time, so a window
 * shorter than a GOP is dispatchable */
    }
    if (need < 1) need = 1;

    /* A file with a known length and a GOP table that is whole before the
 * first read takes the seek reader (seek_rd in gop_job_t), whose store is
 * (GOPs in flight + 1) x readahead and needs neither the window nor the
 * ceiling below. */
    int seek_ok = !whole && nknown > 0 &&
                  hdr_len >= 0 && y264_seekable(in);

    int store_cap = INT_MAX;
    if (!cut_split && per_frame) {
        /* Deadlock-free above one GOP: a stored frame belongs either to a
 * published GOP, which a worker is coding or will pull and consumes in
 * stream order, or to the one GOP still being read, which fits under the
 * floor below. A small ceiling costs occupancy (workers wait for their
 * first frame), never progress. */
        double mb = (double)y264_usable_ram() * Y264_STORE_SHARE / 1048576.0;
        /* The ceiling is for frames above 1080p only. At 1080p the store's
 * natural peak at --threads 0 is ~2000 frames (6 GiB, under the 8 GiB
 * ceiling of a 64 GiB box) and the whole encode stays near 17 GiB, so a
 * ceiling there can only cost occupancy; at 2160p the uncapped store
 * reaches ~15 GiB on top of the encoders' own state and the box pages. */
        if ((uint64_t)W * (uint64_t)H <= (uint64_t)Y264_STORE_MAXFREE_PIX)
            mb = 0;
        if (mb > 0) {
            double fr = mb * 1048576.0 / (double)per_frame;
            store_cap = fr >= INT_MAX ? INT_MAX : (int)fr;
            /* Never below two GOPs: a streamed input publishes a GOP only
 * once its last frame is read, so a ceiling under one GOP's length
 * would stop the reader inside a GOP no worker can start. */
            if (store_cap < 2 * keyint) store_cap = 2 * keyint;
        }
    }

    /* Refuse what will not fit -- but what has to fit is the window, not the
 * clip, so this fires on a machine too small for the requested parallelism
 * rather than on a clip too long for the box.
 *
 * The (--threads + 1) x --keyint window is only ever filled when the split
 * waits for the GOP count before any worker exists (one thread on a pipe,
 * or a forced split). Otherwise the workers start at once, the window
 * narrows to read-ahead, and what bounds the store is its ceiling: pricing
 * the full window refused a piped 2160p encode at --threads 0 on a 64 GiB
 * box that then needs ~8 GiB of input store. */
    int waits_for_split = nknown <= 0 &&
        !(nthreads > 1 && !y264_env("Y264_GOP_FORCE_G") &&
          !y264_env("Y264_GOP_FORCE_K"));
    if (budget && per_frame) {
        long cap = waits_for_split || win_forced ? INT_MAX : store_cap;
        long hold = whole ? y264_projected_frames(in, payload + 6)
                          : window_hold(need, nthreads, cap, seek_ok);
        if (max_frames > 0 && (hold < 0 || hold > max_frames))
            hold = max_frames;
        /* auto above the lag reference drops to it rather than refuse: same bytes */
        if (!whole && !win_forced && (uint64_t)hold * per_frame > budget &&
            g_lag_ref > 0 && nthreads > g_lag_ref) {
            long ref_need = (long)(g_lag_ref + 1) * keyint;
            if (ref_need > need) ref_need = need;
            long ref_hold = window_hold(ref_need, g_lag_ref, cap, seek_ok);
            if (ref_hold < hold) {
                LOGF(LOG_INFO, "y264: %d threads instead of %d to keep the input window inside "
                        "the memory budget\n", g_lag_ref, nthreads);
                nthreads = g_lag_ref;
                need = ref_need;
                hold = ref_hold;
            }
        }
        if (hold > 0 && (uint64_t)hold * per_frame > budget) {
            char nd[32], lim[32];
            fprintf(stderr, "y264: this encode needs %s of memory and the "
                    "limit is %s\n",
                    y264_hsize(nd, sizeof nd, (uint64_t)hold * per_frame),
                    y264_hsize(lim, sizeof lim, budget));
            if (whole)
                fprintf(stderr, "y264:   the cut-split pre-scan cannot read a pipe "
                        "twice, so all %ld frame(s) are resident at once; encode "
                        "from a file\n", hold);
            else
                fprintf(stderr, "y264:   the threaded path streams, but its "
                        "window is (--threads + 1) x --keyint = %ld frame(s); "
                        "lower either, or set Y264_STREAM_WINDOW\n", hold);
            y264_mem_advice(budget, budget_from_env, per_frame, W, H);
            scan_plan_free(&plan);
            return 1;
        }
    }

    gop_job_t job;
    memset(&job, 0, sizeof job);
    job.param = param;                              /* replaced below with `p` */
    job.keyint = keyint; job.width = W; job.height = H;
    job.tp_grid = tp_grid;
    job.tp_vbv = tp_vbv;
    job.csp = param->csp; job.sub_w = g_sub_w; job.sub_h = g_sub_h;
    job.window = whole ? INT_MAX : (int)need;
    job.store_cap = store_cap;
    job.want_fst = g_frame_stats != NULL;
    job.seg = calloc(FS_SEG_MAX, sizeof(frame_t *));
    if (!job.seg) { fprintf(stderr, "y264: out of memory\n"); scan_plan_free(&plan); return 1; }
    pthread_mutex_init(&job.lock, NULL);
    pthread_cond_init(&job.cv_space, NULL);
    pthread_cond_init(&job.cv_ready, NULL);
    pthread_cond_init(&job.cv_emit, NULL);

    /* With n in hand the GOP table is built whole before a frame is read, and
 * every scheduling decision below is the one a whole-input read would make. */
    int n = -1, n_gops = 0, early = 0;
    if (plan.n > 0) {
        n = plan.n;
        job.gop_start = NULL;
        n_gops = scan_apply(&job, param, n, plan.idr, plan.shots, plan.ns);
        job.gops_final = 1;
        scan_plan_free(&plan);
    } else if (nknown > 0 && !cut_split) {
        n = (int)nknown;
        /* --open-gop: one sequence, so one instance. See g_open_gop. */
        n_gops = g_open_gop ? 1 : (n + keyint - 1) / keyint;
        job.gops_cap = n_gops;
        job_rc_alloc(&job, n_gops);
        job.gop_start = xmalloc((size_t)(n_gops + 1) * sizeof(int));
        job.gop_data  = xcalloc((size_t)n_gops, sizeof(uint8_t *));
        job.gop_size  = xcalloc((size_t)n_gops, sizeof(size_t));
        job.gop_done  = xcalloc((size_t)n_gops, 1);
        job.gop_fst   = job.want_fst ? xcalloc((size_t)n_gops, sizeof(char *)) : NULL;
        for (int i = 0; i < n_gops; i++) job.gop_start[i] = i * keyint;
        job.gop_start[n_gops] = n;
        job.n_gops = n_gops;
        job.gops_final = 1;
    } else {
        job.gop_start = xmalloc(sizeof(int));
        job.gop_start[0] = 0;
    }

    /* Narrow the window before the reader starts, not after g is planned: the
 * planning below (and the priming encoder_open) is long enough for a reader
 * running against the worst-case budget to have filled it, and a peak set
 * once is a peak. g is not known yet, but it is at most one worker per GOP,
 * and the real g lowers this again where it is smaller.
 *
 * Only with the frame count in hand. A pipe's dispatcher blocks until either
 * EOF or the (nthreads+1)'th GOP boundary arrives, so it needs that much
 * READ, and no worker exists yet to open the starvation valve: narrowing
 * here deadlocks the two threads against each other (reproduced at
 * --threads 8 --keyint 25 on a pipe). That path narrows below instead, once
 * the split is decided. */
    if (job.window != INT_MAX && !win_forced && n_gops > 0) {
        int gmax = n_gops < nthreads ? n_gops : nthreads;
        long w = (long)(gmax + 1) * STREAM_READAHEAD;
        if (w < job.window) job.window = (int)w;
    }
    if (seek_ok && n_gops > 0 && job.gops_final) {
        job.gop_rd = malloc((size_t)n_gops * sizeof(int));
        job.gop_cons = malloc((size_t)n_gops * sizeof(int));
        if (!job.gop_rd || !job.gop_cons) {
            fprintf(stderr, "y264: out of memory\n");
            free(job.gop_rd); free(job.gop_cons);
            job_rc_free(&job); free(job.seg); free(job.gop_start);
            free(job.gop_data); free(job.gop_size); free(job.gop_done);
            return 1;
        }
        for (int i = 0; i < n_gops; i++) job.gop_rd[i] = job.gop_cons[i] = job.gop_start[i];
        job.seek_rd = 1;
        job.readahead = (int)STREAM_READAHEAD;
    }

    reader_arg_t ra = {
        .j = &job, .in = in,
        .stop_at = nknown > 0 && !whole ? nknown : max_frames,
        .ys = y_size, .cs = c_size,
        .keyint = keyint, .hdr_len = nknown > 0 ? hdr_len : -1,
        .verify_eof = nknown > 0 && !whole &&
                      (max_frames <= 0 || nknown < max_frames),
        .max_hold = whole && budget && per_frame ? (long)(budget / per_frame) : 0,
        .base = job.seek_rd ? ftello(in) : 0,
        .rec = g_raw_input ? payload : (uint64_t)(hdr_len + 1) + payload,
    };
    pthread_t rtid;
    /* The reader is joined on several paths and one of them runs BEFORE the
 * common teardown: --cut-split waits the reader out to get the whole input,
 * and the exit below then joined the same thread again. Joining a pthread_t
 * twice is undefined, and the sanitiser says so ("Joining already joined
 * thread") on every --cut-split, --plan idr and --qpfile-with-a-key-frame
 * run. One flag, every join site guarded. */
    int rd_joined = 0;
    if (pthread_create(&rtid, NULL, job.seek_rd ? y4m_reader_seek : y4m_reader, &ra) != 0) {
        fprintf(stderr, "y264: cannot start the input reader\n");
        job_rc_free(&job); free(job.seg); free(job.gop_start);
        return 1;
    }

    if (whole) {
        /* A pipe: the reader fills unbounded (up to the memory limit, which
 * it checks as it goes) and we wait it out, so the pre-scan sees every
 * frame. */
        if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
        n = job.n_read;
        if (job.rerr) { n = 0; }
        if (n > 0) {
            const void **luma = xmalloc((size_t)n * sizeof(*luma));
            int *lstride = xmalloc((size_t)n * sizeof(*lstride));
            unsigned char *idr = xcalloc((size_t)n, 1);
            /* the encoder sees the --crop-rect window, so the scan does too */
            size_t yoff = ((size_t)g_crop_t * W + g_crop_l) * (size_t)g_enc_sample_sz;
            for (int i = 0; i < n; i++) {
                luma[i] = (const uint8_t *)job.seg[i >> FS_SEG_SH][i & (FS_SEG_N - 1)].y + yoff;
                lstride[i] = W;
            }
            yah264_shot_t *shots = NULL;
            int ns = -1;
            if (g_shot_table || g_shot_crf || g_open_gop) {
                /* The shot table (S1): the same scan, aggregated per cut.
 * --open-gop needs the same aggregation for a different reason: the
 * scan's IDR map holds the keyint cadence as well as the cuts, and
 * only the cuts may split. */
                shots = malloc((size_t)n * sizeof(*shots));
                ns = shots ? g_api->scan_shots(param, luma, lstride, n, nthreads,
                                               g_api->depth, idr, shots, n) : -1;
            } else
                g_api->scan_idr_frames(param, luma, lstride, n, nthreads,
                                       g_api->depth, idr);
            n_gops = scan_apply(&job, param, n, idr, shots, ns);
            free(shots); free(luma); free(lstride); free(idr);
        }
        job.gops_final = 1;
    } else if (n < 0) {
        /* No length to read the count off (a pipe). Wait for the split to be
 * decidable rather than guessing, which costs nothing: either EOF
 * arrives first and n is exact, or a (nthreads+1)'th GOP arrives and the
 * schedule is pinned WITHOUT n. The second case is why this fallback
 * costs no quality (docs/threading.md): once n_gops > nthreads
 * the code below takes g = nthreads,
 * k = 1, and the longest-first queue's own per-GOP share
 * ceil(len*nthreads/n) is exactly 1 for every GOP too (n > nthreads*keyint
 * there), with its order identity because all full GOPs tie and the short
 * tail sorts last. So the streamed schedule equals the buffered one, and
 * the ABR drain split that moves bits at k=8 never sees a different k.
 * The bounded wait is at most the window, which is already resident. */
        /* It is not free, though: on a pipe the wait is a serial read of the
 * whole window before any GOP starts. 2880 frames of 1080p (9 GB) took
 * 5.5 s to arrive on a loaded box (2026-09-26), against a 12.7 s encode
 * of the same clip at night, and it is what holds the peak RSS at the
 * full window. Early dispatch skips it and takes the streamed plan whatever the clip turns
 * out to be, never the EOF-first one, so the plan cannot depend on how
 * fast the pipe delivered. Night A/B 2026-09-26, default threads: 1080p
 * segments 1.29-2.22x -> 0.98-1.24x the reference encoder's wall (KMIN 3), 2160p
 * 2.18-2.33x -> 1.28-1.29x (KMIN 2); BD-rate against the wait within
 * +/-0.12% on the three 1080p segments. One thread keeps the wait, since one worker gains nothing
 * from starting early and --threads 1 must write what it always wrote;
 * the forced splits keep it too, since their point is a fixed share. */
        if (nthreads > 1 && !y264_env("Y264_GOP_FORCE_G") &&
            !y264_env("Y264_GOP_FORCE_K")) {
            early = 1;
        } else {
            /* The reader has to be able to reach the (nthreads+1)'th GOP
 * boundary, and no worker exists yet to open the valve, so this wait
 * opens it itself: with a window or store ceiling shorter than that
 * (Y264_STREAM_WINDOW below --keyint, say) the reader otherwise parked
 * at the window and this loop waited forever. */
            pthread_mutex_lock(&job.lock);
            job.predispatch = 1;
            pthread_cond_broadcast(&job.cv_space);
            while (!job.abort_ && !job.gops_final && job.n_gops <= nthreads)
                pthread_cond_wait(&job.cv_ready, &job.lock);
            job.predispatch = 0;
            if (job.gops_final) { n = job.n_read; n_gops = job.n_gops; }
            pthread_mutex_unlock(&job.lock);
        }
    }

    /* under the lock: with early dispatch nothing above waited on the
     * reader, which may be setting these right now */
    pthread_mutex_lock(&job.lock);
    int stop_early = job.rerr || (job.gops_final && job.n_gops == 0);
    pthread_mutex_unlock(&job.lock);
    if (stop_early) {
        pthread_mutex_lock(&job.lock);
        job.abort_ = 1;
        pthread_cond_broadcast(&job.cv_space);
        pthread_mutex_unlock(&job.lock);
        if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
        int bad = job.rerr;
        fs_free(&job);
        job_rc_free(&job); free(job.gop_start);
        free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_rd); free(job.gop_cons);
        return bad;
    }
    /* When the split is still growing, job.gop_start is the reader's to realloc,
 * so nothing outside the lock may hold a pointer into it -- and nothing
 * below needs to, because the only consumers of a whole-clip GOP table are
 * the two heuristics that this branch does not run. n_gops here is a
 * placeholder that makes g and k come out at nthreads and 1. */
    int gstart_known = n >= 0;
    int *gstart = gstart_known ? job.gop_start : NULL;
    if (!gstart_known) n_gops = nthreads + 1;

    /* 2-pass: hand each GOP its own slice of the stats round-trip. The GOP
 * split is settled by here and depends on nothing but the input and the
 * params, so both passes derive the same boundaries -- and pass 2 checks
 * that against the ones pass 1 recorded rather than trusting it. */
    char **gop_stats = NULL;
    double *gop_target = NULL;
    if (param->rc.method == YAH264_RC_2PASS && param->rc.stats && !gstart_known) {
        /* Both halves of the round-trip are indexed by the GOP split, so a split
 * that is still being discovered has nothing to hand out. Two-pass needs
 * to read the input twice anyway, which a pipe cannot do. */
        fprintf(stderr, "y264: two-pass needs a seekable input on the threaded "
                "path (the GOP split has to be known before pass 1 writes its "
                "per-GOP stats); encode from a file, or add --threads 1\n");
        pthread_mutex_lock(&job.lock);
        job.abort_ = 1;
        pthread_cond_broadcast(&job.cv_space);
        pthread_mutex_unlock(&job.lock);
        if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
        fs_free(&job);
        job_rc_free(&job); free(job.gop_start);
        free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_rd); free(job.gop_cons);
        return 1;
    }
    if (param->rc.method == YAH264_RC_2PASS && param->rc.stats) {
        gop_stats = xcalloc((size_t)n_gops, sizeof(char *));
        for (int i = 0; i < n_gops; i++)
            gop_stats[i] = tp_gop_path(param->rc.stats,
                                       param->rc.pass == 2 ? "p2gop" :
                                       param->rc.pass == 3 ? "p3gop" : "p1gop", i);
        /* before any exists, so a signal can't strand one */
        clean_register(gop_stats, n_gops);
        /* pass 3 needs BOTH halves: the split, because it reads, and the merge,
 * because it writes. The worker rewrites its own slice file in place, so
 * one path per GOP still serves both directions. */
        if (param->rc.pass >= 2) {
            int fn = param->timebase.fps_num > 0 ? param->timebase.fps_num : 25;
            int fd = param->timebase.fps_den > 0 ? param->timebase.fps_den : 1;
            gop_target = xcalloc((size_t)n_gops, sizeof(double));
            int sr = tp_split_pass2(param->rc.stats, gop_stats, gop_target, gstart,
                                    n_gops, param->rc.bitrate,
                                    (double)fn / fd * (param->interlaced ? 2 : 1), param);
            if (sr != 0) {
                if (sr == -1)       /* -2 is out of memory, already said */
                    fprintf(stderr, "y264: pass %d cannot use '%s' (the line above says "
                            "why): it was damaged, or a pass 1 with other options wrote it\n",
                            param->rc.pass, stats_shown(param->rc.stats));
                tp_free_paths(gop_stats, n_gops, 1);
                free(gop_target);
                pthread_mutex_lock(&job.lock);
                job.abort_ = 1;
                pthread_cond_broadcast(&job.cv_space);
                pthread_mutex_unlock(&job.lock);
                if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
                fs_free(&job);
                job_rc_free(&job); free(job.gop_start);
                free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_rd); free(job.gop_cons);
                return 1;
            }
        }
    }

    int wfcap = g_api->frame_thread_cap(W, H);
    int brun = param->bframes > 7 ? 7 : param->bframes;     /* the encoder's clamp */
    gop_plan_in_t pin = {
        .n_gops = n_gops, .n = n, .gstart_known = gstart_known, .wfcap = wfcap,
        .early = early, .store_cap = store_cap, .seek_rd = job.seek_rd, .keyint = keyint,
        .la = brun > 0 && param->rc.lookahead > 0 && param->rc.lookahead < brun + 2
                  ? brun + 2 : param->rc.lookahead,
        .gstart = gstart, .per_frame = per_frame,
        .mem_budget = y264_mem_budget(),
    };
    gop_plan_t pl;
    gop_plan(nthreads, &pin, &pl);
    int g = pl.g, k = pl.k, mem_g = pl.mem_g;
    int *qk = pl.qk, *qorder = pl.qorder;
    if (mem_g) {
        char e[32], b[32];
        LOGF(LOG_INFO, "y264: %d GOP worker(s) instead of %d to stay inside the "
                "memory budget (about %s of %s; --max-memory sets it)\n", g, pl.g0,
                y264_hsize(e, sizeof e, pl.mem_est), y264_hsize(b, sizeof b, pin.mem_budget));
    }
    /* A wavefront refuses threads past its grid's critical-path knee (the
 * encoder clamps to it
 * regardless), so a share above the cap is not a share -- it is a thread
 * that will never be created. Cap what a worker is offered; gop_plan has
 * already handed the refused threads to a worker that will still use them. */
    yah264_param_t p = *param;
    p.frame_threads = k < wfcap ? k : wfcap;
    yah264_param_t *wp = NULL; int *owner = NULL;
    if (pl.kw) {
        wp = xmalloc((size_t)g * sizeof(*wp));
        owner = xmalloc((size_t)n_gops * sizeof(int));
        for (int w = 0; w < g; w++) { wp[w] = *param; wp[w].frame_threads = pl.kw[w]; owner[w] = w; }
        free(pl.kw);
    }
    int uneven = owner != NULL, queued = qk != NULL;
    int *lag_k = NULL;
    if (g_lag_ref > 0 && g_lag_ref < nthreads) {
        gop_plan_in_t rin = pin;
        if (!gstart_known) rin.n_gops = g_lag_ref + 1;     /* the placeholder above, for that budget */
        gop_plan_t rl;
        gop_plan(g_lag_ref, &rin, &rl);
        lag_k = rl.kw ? rl.kw : rl.qk;      /* at most one is set */
        free(rl.qorder);
        job.lag_t = g_lag_ref;
        job.lag_uniform = rl.k < wfcap ? rl.k : wfcap;
        job.lag_k = lag_k;
        job.lag_conc = early_conc_for(job.store_cap, keyint, rl.g, rl.mem_g);
    }
    if (qorder && cut_split && !whole)
        gop_order_horizon(qorder, gstart, n_gops, (long)(nthreads + 1) * keyint / 2);

    /* Say what the lookahead lead costs, in the units a latency-sensitive user
 * budgets in. k is the critical worker's share whichever split ran above,
 * so this is the delay on the path that decides the wall. */
    {
        yah264_param_t lp = p;
        lp.frame_threads = k;
        int lead = g_api->lookahead_delay(&lp);
        if (lead > 0) {
            int fn = param->timebase.fps_num > 0 ? param->timebase.fps_num : 25;
            int fd = param->timebase.fps_den > 0 ? param->timebase.fps_den : 1;
            double fps = (double)fn / fd;
            LOGF(LOG_INFO, "y264: lookahead lead %d frame(s) buffered "
                    "(+%.1f ms of latency at %.4g fps); --sync-lookahead 0 or "
                    "--tune zerolatency for none\n", lead, lead * 1000.0 / fps, fps);
        }
    }

    /* Prime the shared dispatch table single-threaded before the workers run.
 * It is also the one place a PARAMETER refusal can be caught on this path:
 * a worker whose encoder_open returns NULL emits no NAL and the run used to
 * finish with status 0 and an empty file. Every worker opens with the same
 * parameters, so if this one is refused they all are. */
    int scratch = stats_is_tmp(param->rc.stats);    /* pass 3 rewrites its copy */
    if (scratch) clean_hold();
    yah264_encoder_t *prime = g_api->encoder_open(param);
    if (scratch) clean_release();
    int stats_clash = prime && param->rc.method == YAH264_RC_2PASS && param->rc.pass != 2
                      && stats_now_clash(param->rc.stats);
    if (stats_clash) {
        g_api->encoder_close(prime);
        prime = NULL;               /* the caller takes back the output */
    }
    if (!prime) {
        if (!stats_clash)
            fprintf(stderr, "y264: encoder_open failed\n");
        tp_free_paths(gop_stats, n_gops, 1);
        free(gop_target);
        pthread_mutex_lock(&job.lock);
        job.abort_ = 1;
        pthread_cond_broadcast(&job.cv_space);
        pthread_mutex_unlock(&job.lock);
        if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
        fs_free(&job);
        job_rc_free(&job); free(job.gop_start);
        free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_rd); free(job.gop_cons);
        return stats_clash ? 2 : 1;
    }
    g_api->encoder_close(prime);
    /* every refusal on this path is behind us, and no worker has written */
    if (out_cut() != 0) {
        tp_free_paths(gop_stats, n_gops, 1);
        free(gop_target);
        pthread_mutex_lock(&job.lock);
        job.abort_ = 1;
        pthread_cond_broadcast(&job.cv_space);
        pthread_mutex_unlock(&job.lock);
        if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
        fs_free(&job);
        job_rc_free(&job); free(job.gop_start);
        free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_rd); free(job.gop_cons);
        return 1;
    }

    job.param = &p;
    /* the seek reader is already running and reads these under the lock;
     * a new generation restarts its scan in the new order */
    pthread_mutex_lock(&job.lock);
    job.wparam = wp; job.gop_owner = owner;
    job.gop_order = qorder; job.gop_k = qk;
    job.order_gen++;
    pthread_cond_broadcast(&job.cv_space);
    pthread_mutex_unlock(&job.lock);
    job.gop_stats = gop_stats; job.gop_target = gop_target;
    job.stream_start = !gstart_known && !cut_split && !qorder && !owner &&
                       !gop_stats && !job.gop_rf && param->rc.bitrate <= 0 &&
                       job.keyint > 0;
    /* The early start indexes the per-GOP arrays before the reader has
 * pushed a boundary, so they have to exist from the outset. */
    if (job.stream_start) {
        pthread_mutex_lock(&job.lock);
        if (job.gops_cap == 0) gop_grow(&job);
        pthread_mutex_unlock(&job.lock);
    }
    /* Narrow the window to what the workers actually hold. Because frames are
 * retired per frame, g x keyint is the wrong size by two orders: a worker's
 * encoder copies each frame into its own lookahead ring before
 * encoder_encode returns, so a worker holds ONE input frame at a time and
 * everything else the window carries is read-ahead. g + 1 lots of it is
 * generous at 16 frames each, and it is a budget rather than a bound -- a
 * worker that starves overrides it, so a forced g needs no widening of its own.
 *
 * Y264_STREAM_WINDOW overrides the whole thing, clamped by the worst case
 * above so this can only ever lower it. */
    if (job.window != INT_MAX && !win_forced) {
        long w = (long)(g + 1) * STREAM_READAHEAD;
        if (w < job.window) {
            pthread_mutex_lock(&job.lock);
            job.window = (int)w;
            pthread_cond_broadcast(&job.cv_space);
            pthread_mutex_unlock(&job.lock);
        }
    }

    job.nworkers = g;
    if (job.seek_rd) {
        int *wt = malloc((size_t)g * sizeof(int));
        for (int t = 0; wt && t < g; t++) wt[t] = -1;
        pthread_mutex_lock(&job.lock);
        job.wait_at = wt;               /* NULL just goes without the check */
        pthread_mutex_unlock(&job.lock);
    }
    /* Concurrent ABR GOPs share one rate factor:
 * chained through the carry, the first W GOPs each solve their own rate
 * problem from a cold start and every later one inherits a ledger W GOPs
 * stale, so an easy GOP spends what a hard one does. Measured on sollevante
 * 1080p capped VBR at 12.5 Mbit/s: 6 parallel GOPs read VMAF-NEG 87.4 where
 * the same encode with one GOP worker read 89.8. Not where a GOP must
 * re-encode identically alone (--gop-threads, the engine contract), nor
 * under two-pass, whose budget is already per GOP. */
    if (g > 1 && param->rc.bitrate > 0 && param->rc.method != YAH264_RC_2PASS && !g_gop_threads)
        job.rc_shared = g_api->rc_shared_new();
    if (param->rc.method == YAH264_RC_2PASS && param->rc.pass >= 2
        && param->rc.vbv_maxrate > 0 && param->rc.vbv_bufsize > 0) {
        double fn = param->timebase.fps_num > 0 ? param->timebase.fps_num : 25;
        double fd = param->timebase.fps_den > 0 ? param->timebase.fps_den : 1;
        job.vw_on = 1;
        job.vw_size = param->rc.vbv_bufsize * 1000.0;
        job.vw_rate = param->rc.vbv_maxrate * 1000.0 / (fn / fd * (param->interlaced ? 2 : 1));
        job.vw_fill = param->rc.vbv_init <= 0 ? job.vw_size
                    : param->rc.vbv_init <= 1.0 ? param->rc.vbv_init * job.vw_size
                    : param->rc.vbv_init * 1000.0;
        if (job.vw_fill > job.vw_size) job.vw_fill = job.vw_size;
    }
    if (early) {
        job.early_t = nthreads;
        job.early_kmin = EARLY_KMIN;
        job.early_cap = wfcap;
        job.early_conc = early_conc_for(job.store_cap, keyint, g, mem_g);
        if (max_frames > 0 && keyint > 0 && max_frames <= INT_MAX)
            job.early_n = (int)((max_frames + keyint - 1) / keyint);
    }
    if (g_gop_trace) {
        pthread_mutex_lock(&job.lock);
        int nr = job.n_read;
        pthread_mutex_unlock(&job.lock);
        fprintf(stderr, "gop-trace dispatch t %.3f read %d gops %d%s workers %d k %d slots 0\n",
                gop_trace_now(), nr, n_gops, gstart_known ? "" : "+",
                g, k);
    }
    (void)rc_carry_on();    /* warm the lazy static before the workers race on it */
    pthread_t *tid = xmalloc((size_t)g * sizeof(pthread_t));
    gop_arg_t *wa = xmalloc((size_t)g * sizeof(*wa));
    for (int t = 0; t < g; t++) {
        wa[t].j = &job; wa[t].wid = t;
        if (pthread_create(&tid[t], NULL, gop_worker, &wa[t]) != 0) die("cannot start the encoder's threads");
    }

    /* Write each GOP as it finishes, lowest un-emitted first, instead of holding
 * every GOP's bytes to the join. The compressed side is small next to the
 * input -- 9 GB for a two-hour title at 10 Mbit/s -- but holding it grows
 * without bound in exactly the same way, so a bounded input window with an
 * unbounded output buffer would still be a clip-length ceiling.
 *
 * The cost of streaming the output is that a read error past the first
 * published GOP finds bytes already written. That is the honest
 * behaviour for a streaming encoder and it is what the exit code is for;
 * the alternative is holding the whole stream to be able to withdraw it. */
    int emitted = 0, wr_err = 0;
    for (;;) {
        uint8_t *buf = NULL;
        size_t sz = 0;
        long done = 0, total = 0;
        pthread_mutex_lock(&job.lock);
        for (;;) {
            if (job.abort_) break;
            if (job.gops_final && emitted >= job.n_gops) break;
            if (emitted < job.n_gops && job.gop_done[emitted]) break;
            pthread_cond_wait(&job.cv_emit, &job.lock);
        }
        int fin = job.abort_ || (job.gops_final && emitted >= job.n_gops);
        if (!fin) {
            buf = job.gop_data[emitted]; sz = job.gop_size[emitted];
            job.gop_data[emitted] = NULL;
            job.held -= sz;
            /* frames written, not read */
            done = job.gop_start[emitted + 1];
            total = job.gops_final ? job.gop_start[job.n_gops] : 0;
        }
        pthread_mutex_unlock(&job.lock);
        if (fin) break;
        gop_emit(&job, out, emitted, buf, sz, &wr_err);
        emitted++;
        progress(done, total);
        if (wr_err) {
            pthread_mutex_lock(&job.lock);
            job.abort_ = 1;
            pthread_cond_broadcast(&job.cv_space);
            pthread_cond_broadcast(&job.cv_ready);
            pthread_mutex_unlock(&job.lock);
            break;
        }
    }

    for (int t = 0; t < g; t++)
        pthread_join(tid[t], NULL);
    if (!rd_joined) { pthread_join(rtid, NULL); rd_joined = 1; }
    if (job.rc_shared) { g_api->rc_shared_free(job.rc_shared); job.rc_shared = NULL; }
    if (job.vw_on && job.vw_vcl)
        vbv_walk_au(&job);                      /* the stream's last picture */
    if (job.vw_under)
        fprintf(stderr, "y264: warning: %ld picture(s) underflowed the VBV buffer\n",
                job.vw_under);
    if (g_gop_trace) {
        double pc, pi;
        gop_trace_proc(&pc, &pi);
        fprintf(stderr, "gop-trace done t %.3f pcpu %.3f pinstr %.0f\n", gop_trace_now(), pc, pi);
    }
    free(wa); free(wp); free(owner); free(qk); free(qorder); free(lag_k);

    progress_done();
    n = job.n_read;
    n_gops = job.n_gops;

    /* Pass 1's per-GOP files are complete only now: the encoder flushes its
 * lagged RC tail and fcloses the stats FILE inside encoder_close, which the
 * worker calls before it publishes the GOP. */
    int tp_rc = 0;
    /* a run that already failed has GOPs short of records, and its own error
     * said why: merging would only add a misleading count */
    int failed = wr_err || job.rerr || job.lost || job.abort_ || g_gop_encode_err
                 || g_force_reject;
    if (gop_stats && param->rc.pass != 2 && !failed)
        tp_rc = tp_merge_pass1(param->rc.stats, gop_stats, job.gop_start, n_gops, param, job.tp_vbv)
                ? 1 : 0;
    tp_free_paths(gop_stats, n_gops, 1);
    free(gop_target);

    int busy = g < n_gops ? g : n_gops;
    /* early dispatch: the first GOP is an edge and takes the whole budget, up to the cap */
    int width = g_gop_threads > 0 ? g_gop_threads : early ? (wfcap < nthreads ? wfcap : nthreads) : k;
    LOGF(LOG_INFO, "y264: encoded %d frame(s) in %d GOP(s) on %d GOP-worker(s)"
            " x %d frame-thread(s)%s, window %d frame(s)\n", n, n_gops, busy, width,
            uneven ? " (frame-weighted)" :
            queued ? " (longest-first, per-GOP)" :
            early ? " (early dispatch, per-GOP)" :
            gstart_known ? "" : " (streamed split)",
            job.window == INT_MAX ? n : job.window);

    for (int i = 0; i < n_gops; i++) free(job.gop_data[i]);
    fs_free(&job);
    free(tid);
    free(job.gop_data); free(job.gop_size); free(job.gop_done); free(job.gop_start); free(job.gop_rd); free(job.gop_cons); free(job.idr_run);
    free(job.wait_at);
    job_rc_free(&job);
    pthread_mutex_destroy(&job.lock);
    pthread_cond_destroy(&job.cv_space);
    pthread_cond_destroy(&job.cv_ready);
    pthread_cond_destroy(&job.cv_emit);
    return tp_rc ? tp_rc : (wr_err || job.rerr || job.lost);
}

/* Read one newline-terminated header line (Y4M stream or frame header) into buf.
 * Returns line length excluding the newline, -1 on EOF/error before any byte,
 * -2 when the input ends partway through a line (a frame header cut short is
 * a truncated file, not a clean end), or -3 when cap - 1 bytes pass with no
 * newline: a malformed line, and reading on would take the rest of the input.
 * A CRLF line ends at its '\r' in buf, so a last tag like XCOLORRANGE=FULL
 * still reads, while the length counts it: the length sizes a frame record. */
static int read_line(FILE *f, char *buf, int cap)
{
    int n = 0, any = 0;
    int c;
    while ((c = fgetc(f)) != EOF) {
        any = 1;
        if (c == '\n') {
            buf[n] = '\0';
            if (n > 0 && buf[n - 1] == '\r')
                buf[n - 1] = '\0';
            return n;
        }
        if (n == cap - 1) {
            buf[n] = '\0';
            return -3;
        }
        buf[n++] = (char)c;
    }
    buf[n] = '\0';
    return any ? -2 : -1;
}

/* the message for a frame header read_line failed on (-2 or -3) */
static void hdr_fail_report(int len, long frame, int cap)
{
    if (len == -3)
        fprintf(stderr, "y264: frame %ld's header has no newline in its first %d bytes: "
                "the input is malformed\n", frame + g_seek_frames, cap - 1);
    else
        fprintf(stderr, "y264: short read on frame %ld\n", frame + g_seek_frames);
}

/* --- the serial path's reader ---------------------------------------------
 *
 * One frame of input for the serial path: 1 read, 0 clean EOF, -1 a header
 * that isn't FRAME (left in line for the message), -2 a short read, -3 a
 * sample above the depth's maximum (left in *bad), -4 a header with no
 * newline within the line buffer. */
static int serial_read_frame(FILE *in, uint8_t *y, uint8_t *u, uint8_t *v,
                             size_t y_size, size_t c_size, char *line, int cap,
                             unsigned *bad)
{
    if (g_raw_input) {
        int c = fgetc(in);
        if (c == EOF) return 0;
        ungetc(c, in);
    } else {
        int len = read_line(in, line, cap);
        if (len == -1) return 0;
        if (len == -3) return -4;
        if (len < 0) return -2;                 /* a cut-off header is a short read */
        if (strncmp(line, "FRAME", 5) != 0) return -1;
    }
    int rp = read_planes3(in, y, u, v, y_size, c_size, bad);
    if (rp == RP_RANGE) return -3;
    return rp == RP_OK ? 1 : -2;
}

/* Above one thread the serial path reads on a thread of its own, the way the
 * GOP-parallel path does, so the read of frame n+1 overlaps the encode of
 * frame n. The serial path is what --intra-refresh, --hw, --open-gop on a
 * pipe, an unsplittable pass 2 and --dump-recon take, and a 4K frame off a
 * USB disk is a read worth hiding. The encoder copies each picture it is
 * handed, so a slot is free again once encode returns. --threads 1 keeps the
 * inline read. */
#define SERIAL_RD_BYTES ((size_t)64 << 20)   /* the 2-slot floor passes it above 32 MB a frame */

typedef struct {
    FILE *in;
    long max_frames;
    size_t y_size, c_size, y_bytes, c_bytes;
    int nslot;
    uint8_t **buf;
    long nread, ntaken;
    int status;                 /* 0 while running, 2 at EOF or max_frames, else the read's error */
    int stop;
    int reading;                /* inside a read, where a stalled pipe can hold it */
    int file;                   /* a regular file, whose reads always finish */
    char line[512];
    unsigned bad;               /* the offending sample when the read answered -3 */
    pthread_mutex_t lock;
    pthread_cond_t cv_full, cv_space;
} serial_rd_t;

static void *serial_reader(void *arg)
{
    serial_rd_t *r = arg;
    int s = 0;
    y264_thread_name("y264-serial-rd");
    for (long i = 0; r->max_frames == 0 || i < r->max_frames; i++) {
        pthread_mutex_lock(&r->lock);
        while (!r->stop && r->nread - r->ntaken >= r->nslot)
            pthread_cond_wait(&r->cv_space, &r->lock);
        int stop = r->stop;
        r->reading = !stop;
        pthread_mutex_unlock(&r->lock);
        if (stop) return NULL;
        uint8_t *b = r->buf[i % r->nslot];
        s = serial_read_frame(r->in, b, b + r->y_bytes, b + r->y_bytes + r->c_bytes,
                              r->y_size, r->c_size, r->line, sizeof r->line, &r->bad);
        pthread_mutex_lock(&r->lock);
        r->reading = 0;
        if (s == 1) r->nread++;
        pthread_cond_signal(&r->cv_full);
        pthread_mutex_unlock(&r->lock);
        if (s != 1) break;
    }
    pthread_mutex_lock(&r->lock);
    r->status = s < 0 ? s : 2;    /* 2 is EOF, and so is reaching max_frames */
    pthread_cond_signal(&r->cv_full);
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static int serial_rd_start(serial_rd_t *r, pthread_t *tid)
{
    size_t frame = r->y_bytes + 2 * r->c_bytes;
    size_t cap = SERIAL_RD_BYTES;
    /* an explicit --max-memory budgets the encoder too, so the ring takes
     * at most a quarter of it; a quarter too small for two frames keeps the
     * inline read, which holds one */
    if (g_max_mem_mb > 0) {
        uint64_t m = ((uint64_t)g_max_mem_mb << 20) / 4;
        if (m / frame < 2) return -1;
        if (m < cap) cap = (size_t)m;
    }
    size_t n = cap / frame;
    r->nslot = n < 2 ? 2 : n > 64 ? 64 : (int)n;
    struct stat st;
    r->file = fstat(fileno(r->in), &st) == 0 && S_ISREG(st.st_mode);
    r->buf = calloc((size_t)r->nslot, sizeof *r->buf);
    int ok = r->buf != NULL;
    for (int i = 0; ok && i < r->nslot; i++)
        ok = (r->buf[i] = malloc(frame)) != NULL;
    if (ok) {
        pthread_mutex_init(&r->lock, NULL);
        pthread_cond_init(&r->cv_full, NULL);
        pthread_cond_init(&r->cv_space, NULL);
        if (pthread_create(tid, NULL, serial_reader, r) == 0) return 0;
        pthread_mutex_destroy(&r->lock);
        pthread_cond_destroy(&r->cv_full);
        pthread_cond_destroy(&r->cv_space);
    }
    for (int i = 0; r->buf && i < r->nslot; i++) free(r->buf[i]);
    free(r->buf);
    r->buf = NULL;
    return -1;
}

/* The next frame in input order, as serial_read_frame answers, with *b set to
 * it on 1. Frames read before an error or EOF are all handed out first. */
static int serial_rd_take(serial_rd_t *r, uint8_t **b)
{
    pthread_mutex_lock(&r->lock);
    while (r->nread == r->ntaken && !r->status)
        pthread_cond_wait(&r->cv_full, &r->lock);
    int s = 1;
    if (r->nread > r->ntaken) *b = r->buf[r->ntaken % r->nslot];
    else s = r->status == 2 ? 0 : r->status;
    pthread_mutex_unlock(&r->lock);
    return s;
}

static void serial_rd_release(serial_rd_t *r)
{
    pthread_mutex_lock(&r->lock);
    r->ntaken++;
    pthread_cond_signal(&r->cv_space);
    pthread_mutex_unlock(&r->lock);
}

/* -1 when the reader is inside a read on anything but a regular file. The
 * join could then wait for as long as a pipe stalls, so it's skipped, the
 * ring and the input are left alone, and the caller has to leave with _exit. */
static int serial_rd_stop(serial_rd_t *r, pthread_t tid)
{
    pthread_mutex_lock(&r->lock);
    r->stop = 1;
    int busy = r->reading && !r->file;
    pthread_cond_signal(&r->cv_space);
    pthread_mutex_unlock(&r->lock);
    if (busy) {
        pthread_detach(tid);   /* never joined: the process is about to _exit */
        return -1;
    }
    pthread_join(tid, NULL);
    for (int i = 0; i < r->nslot; i++) free(r->buf[i]);
    free(r->buf);
    pthread_mutex_destroy(&r->lock);
    pthread_cond_destroy(&r->cv_full);
    pthread_cond_destroy(&r->cv_space);
    return 0;
}

/* x264's one-letter spellings, each a pure alias for the long flag. Rewritten   [x264-ok]
 * in place at the top of the parse loop, so every later reader of argv (the
 * hardware option report, the rate-control mode notes) sees the long name. */
static const char *short_alias(const char *a)
{
    static const char *const map[][2] = {
        { "-I", "--keyint" }, { "-i", "--min-keyint" }, { "-b", "--bframes" },
        { "-r", "--ref" },    { "-f", "--deblock" },    { "-q", "--qp" },
        { "-B", "--bitrate" },{ "-p", "--pass" },       { "-A", "--partitions" },
        { "-m", "--subme" },  { "-t", "--trellis" },
    };
    if (a[0] != '-' || !a[1] || a[2]) return a;
    for (size_t k = 0; k < sizeof map / sizeof *map; k++)
        if (!strcmp(a, map[k][0])) return map[k][1];
    return a;
}

/* ---- option values ------------------------------------------------------
 *
 * Numeric options are validated at the flag, naming the domain. atoi/atof has
 * no failure value: "--qp abc" reads as 0 and encodes at QP 0, and an
 * out-of-range number parses, is found out of range at apply time and dropped
 * WITHOUT a message, so "--ref 0" and "--keyint 0" encode at the default and
 * look like they worked.
 *
 * Parsing is via strtod rather than strtol even for the integer options, so a
 * caller that formats a computed number ("800.0", which every Python str(float)
 * produces) works the way atoi allowed. A non-integral value for an integer
 * option is refused rather than truncated. */
static double opt_num(const char *flag, const char *val, double lo, double hi)
{
    char *end = NULL;
    double v = strtod(val, &end);
    if (end == val || *end || !isfinite(v) || v < lo || v > hi) {
        /* %g renders an INT_MAX bound as "2.14748e+09", which reads as a
 * typo rather than a limit. An open-ended range is clearer stated as
 * one. */
        if (hi >= (double)INT_MAX && lo <= (double)INT_MIN)
            fprintf(stderr, "y264: %s expects a number (got '%s')\n", flag, val);
        else if (hi >= (double)INT_MAX)
            fprintf(stderr, "y264: %s expects %g or more (got '%s')\n",
                    flag, lo, val);
        else
            fprintf(stderr, "y264: %s expects %g..%g (got '%s')\n",
                    flag, lo, hi, val);
        exit(2);
    }
    return v;
}

static long opt_int(const char *flag, const char *val, long lo, long hi);

/* opt_int for an option whose help offers "auto", which maps onto the value
 * that already means the default. */
static long opt_int_auto(const char *flag, const char *val, long lo, long hi, long auto_val)
{
    if (!strcmp(val, "auto")) return auto_val;
    return opt_int(flag, val, lo, hi);
}

static long opt_int(const char *flag, const char *val, long lo, long hi)
{
    double v = opt_num(flag, val, (double)lo, (double)hi);
    if (v != (double)(long)v) {
        fprintf(stderr, "y264: %s expects a whole number %ld..%ld (got '%s')\n",
                flag, lo, hi, val);
        exit(2);
    }
    return (long)v;
}

/* ---- custom quant matrices ----------------------------------------------
 *
 * The lists are raster order (row by row), which is how the JM format writes
 * them and how the reference encoder's per-list options read: the encoder zig-zags them
 * into the SPS. Weights are 1..255; 16 is flat. The per-list options start
 * from flat, so `--cqm4iy L` alone leaves every other list flat.
 *
 * List slots: w4 0..5 = Intra Y/Cb/Cr, Inter Y/Cb/Cr (the SPS order), w8 0..1 =
 * Intra Y, Inter Y. A bit in set4/set8 records a list the user named. */
struct cqm_cli {
    uint8_t w4[6][16], w8[2][64];
    int set4, set8;
};

/* Parse `n` weights separated by commas and/or whitespace from s, stopping at
 * the end of the string. Returns the count read, or -1 on a bad token. */
static int cqm_parse_weights(const char *s, uint8_t *out, int n, const char *what)
{
    int k = 0;
    while (*s) {
        while (*s == ',' || *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) break;
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s || v < 1 || v > 255) {
            fprintf(stderr, "y264: %s: weights are whole numbers 1..255 (at '%.12s')\n",
                    what, s);
            return -1;
        }
        if (k < n) out[k] = (uint8_t)v;
        k++;
        s = end;
    }
    return k;
}

/* One --cqm4* / --cqm8* option. `opt` is the name without the dashes. */
static int cqm_apply_opt(struct cqm_cli *m, const char *opt, const char *val)
{
    static const struct { const char *name; int size, mask; } T[] = {
        /* 4x4: bits 0..5 = Intra Y/Cb/Cr, Inter Y/Cb/Cr; 8x8: bits 0..1 */
        { "cqm4",   16, 0x3f }, { "cqm4i",  16, 0x07 }, { "cqm4p",  16, 0x38 },
        { "cqm4iy", 16, 0x01 }, { "cqm4ic", 16, 0x06 },
        { "cqm4py", 16, 0x08 }, { "cqm4pc", 16, 0x30 },
        { "cqm8",   64, 0x03 }, { "cqm8i",  64, 0x01 }, { "cqm8p",  64, 0x02 },
        { "cqm8iy", 64, 0x01 }, { "cqm8py", 64, 0x02 },
    };
    for (size_t t = 0; t < sizeof T / sizeof *T; t++) {
        if (strcmp(opt, T[t].name)) continue;
        uint8_t w[64];
        char what[32];
        snprintf(what, sizeof what, "--%s", opt);
        int k = cqm_parse_weights(val, w, T[t].size, what);
        if (k < 0) return -1;
        if (k != T[t].size) {
            fprintf(stderr, "y264: %s takes %d comma-separated weights (got %d)\n",
                    what, T[t].size, k);
            return -1;
        }
        for (int i = 0; i < (T[t].size == 16 ? 6 : 2); i++) {
            if (!(T[t].mask >> i & 1)) continue;
            if (T[t].size == 16) memcpy(m->w4[i], w, 16);
            else                 memcpy(m->w8[i], w, 64);
        }
        if (T[t].size == 16) m->set4 |= T[t].mask; else m->set8 |= T[t].mask;
        return 1;
    }
    return 0;
}

/* --cqmfile: the JM text format. Each list is a KEY = followed by its weights
 * in raster order, separated by commas or whitespace and free to span lines;
 * '#' starts a comment. A luma list the file leaves out is flat; a missing Cb
 * list takes that mode's luma list and a missing Cr list takes Cb, the
 * standard's own fall-back order. The 4:4:4 chroma 8x8 keys are accepted and
 * unused, since 4:4:4 never selects the 8x8 transform here. */
static int cqm_read_file(struct cqm_cli *m, const char *path)
{
    static const struct { const char *key; int size, slot; } K[] = {
        { "INTRA4X4_LUMA", 16, 0 }, { "INTRA4X4_CHROMAU", 16, 1 }, { "INTRA4X4_CHROMAV", 16, 2 },
        { "INTER4X4_LUMA", 16, 3 }, { "INTER4X4_CHROMAU", 16, 4 }, { "INTER4X4_CHROMAV", 16, 5 },
        { "INTRA8X8_LUMA", 64, 0 }, { "INTER8X8_LUMA",    64, 1 },
        { "INTRA8X8_CHROMAU", 64, -1 }, { "INTER8X8_CHROMAU", 64, -1 },
        { "INTRA8X8_CHROMAV", 64, -1 }, { "INTER8X8_CHROMAV", 64, -1 },
    };
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "y264: cannot read --cqmfile %s\n", path); return -1; }
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    int ch;
    while (buf && (ch = fgetc(f)) != EOF) {
        if (ch == '#') {                        /* comment to end of line */
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            if (ch == EOF) break;
        }
        if (len + 2 > cap) { char *nb = realloc(buf, cap *= 2); if (!nb) { free(buf); buf = NULL; break; } buf = nb; }
        buf[len++] = (char)ch;
    }
    fclose(f);
    if (!buf) { fprintf(stderr, "y264: --cqmfile %s: out of memory\n", path); return -1; }
    buf[len] = 0;
    memset(m, 0, sizeof *m);
    memset(m->w4, 16, sizeof m->w4);
    memset(m->w8, 16, sizeof m->w8);
    int have4 = 0, rc = 0;
    char *p = buf;
    while (*p) {
        while (*p && !(isalpha((unsigned char)*p) || *p == '_')) {
            if (isdigit((unsigned char)*p)) {
                fprintf(stderr, "y264: --cqmfile %s: weights before any list name\n", path);
                rc = -1; goto out;
            }
            p++;
        }
        if (!*p) break;
        char *k0 = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        size_t kl = (size_t)(p - k0);
        int ki = -1;
        for (size_t t = 0; t < sizeof K / sizeof *K; t++)
            if (strlen(K[t].key) == kl && !strncmp(K[t].key, k0, kl)) ki = (int)t;
        if (ki < 0) {
            fprintf(stderr, "y264: --cqmfile %s: unknown list '%.*s'\n", path, (int)kl, k0);
            rc = -1; goto out;
        }
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '=') {
            fprintf(stderr, "y264: --cqmfile %s: '%s' needs '='\n", path, K[ki].key);
            rc = -1; goto out;
        }
        p++;
        /* the weights run to the next list name */
        char *v0 = p;
        while (*p && !(isalpha((unsigned char)*p) || *p == '_')) p++;
        char save = *p;
        *p = 0;
        uint8_t w[64];
        char what[96];
        snprintf(what, sizeof what, "--cqmfile %s %s", path, K[ki].key);
        int n = cqm_parse_weights(v0, w, K[ki].size, what);
        *p = save;
        if (n < 0) { rc = -1; goto out; }
        if (n != K[ki].size) {
            fprintf(stderr, "y264: %s: needs %d weights (got %d)\n", what, K[ki].size, n);
            rc = -1; goto out;
        }
        if (K[ki].slot < 0) continue;
        if (K[ki].size == 16) { memcpy(m->w4[K[ki].slot], w, 16); have4 |= 1 << K[ki].slot; }
        else                  { memcpy(m->w8[K[ki].slot], w, 64); m->set8 |= 1 << K[ki].slot; }
    }
    for (int base = 0; base < 6; base += 3) {
        if (!(have4 >> (base + 1) & 1)) memcpy(m->w4[base + 1], m->w4[base], 16);
        if (!(have4 >> (base + 2) & 1)) memcpy(m->w4[base + 2], m->w4[base + 1], 16);
    }
    m->set4 = 0x3f;
out:
    free(buf);
    return rc;
}

/* 1 when every list is flat: the same stream as no matrix. */
static int cqm_all_flat(const struct cqm_cli *m)
{
    for (size_t i = 0; i < sizeof m->w4; i++) if ((&m->w4[0][0])[i] != 16) return 0;
    for (size_t i = 0; i < sizeof m->w8; i++) if ((&m->w8[0][0])[i] != 16) return 0;
    return 1;
}

/* ---- --partitions ------------------------------------------------------
 *
 * A comma-separated list of shape names, plus the two words that stand for a
 * whole set. The names are the reference encoder's, so the habit ports; the
 * values behind them are ours (YAH264_PART_* in the public header).
 *
 * `none` and `all` are assignments, not additions: each replaces whatever the
 * list held so far, so `all,p4x4` is `all` and `p8x8,none` is the empty set.
 * Reading them as bits to OR in would make `none` a no-op, which is the one
 * misreading that encodes something nobody asked for and still succeeds. */
static const struct { const char *name; int bit; } PART_NAMES[] = {
    { "p8x8", YAH264_PART_P8X8 },
    { "p4x4", YAH264_PART_P4X4 },
    { "b8x8", YAH264_PART_B8X8 },
    { "i8x8", YAH264_PART_I8X8 },
    { "i4x4", YAH264_PART_I4X4 },
};
#define PART_NAMES_N (sizeof PART_NAMES / sizeof PART_NAMES[0])

static int opt_partitions(const char *val)
{
    int mask = YAH264_PART_NONE;
    const char *p = val;
    if (!*p) {
        fprintf(stderr, "y264: --partitions takes a list, not an empty string; "
                        "'none' is how you ask for no splits at all\n");
        exit(2);
    }
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        int hit = 0;
        if (n == 4 && !strncmp(p, "none", 4)) { mask = YAH264_PART_NONE; hit = 1; }
        else if (n == 3 && !strncmp(p, "all", 3)) { mask = YAH264_PART_ALL; hit = 1; }
        for (size_t k = 0; !hit && k < PART_NAMES_N; k++)
            if (n == strlen(PART_NAMES[k].name) && !strncmp(p, PART_NAMES[k].name, n)) {
                mask |= PART_NAMES[k].bit;
                hit = 1;
            }
        if (!hit) {
            fprintf(stderr, "y264: --partitions: unknown shape '%.*s'; the list is "
                            "p8x8, p4x4, b8x8, i8x8, i4x4, plus none and all\n",
                    (int)n, p);
            exit(2);
        }
        p = comma ? comma + 1 : p + n;
    }
    return mask;
}

/* The resolved set, spelled the way --partitions takes it, for the resolved
 * line. 32 bytes is enough for every mask. */
static const char *part_str(int mask, char *buf, size_t cap)
{
    size_t len = 0;
    if (mask == YAH264_PART_NONE) return "none";
    if (mask == YAH264_PART_ALL)  return "all";
    buf[0] = '\0';
    for (size_t k = 0; k < PART_NAMES_N; k++) {
        if (!(mask & PART_NAMES[k].bit)) continue;
        len += (size_t)snprintf(buf + len, cap - len, "%s%s",
                                len ? "," : "", PART_NAMES[k].name);
        if (len >= cap) { len = cap - 1; break; }
    }
    buf[len] = '\0';
    return buf;
}

/* ---- flags that reach the encoder through an environment variable -------
 *
 * Some knobs a user would reasonably expect as flags have no param field, only
 * an Y264_* variable read deep in the encoder. Promoting one does not need a
 * field: the CLI can set the variable it already reads, before the lazy statics
 * warm at encoder open.
 *
 * The variable stays the final say. That is this repo's escape-hatch
 * convention, scripts and sweeps depend on being able to override a binary's
 * arguments from the environment, and an A/B that stopped working because the
 * command line grew a flag would be a nasty way to find out. But a
 * disagreement is announced rather than resolved in silence -- an env var
 * quietly beating an explicit flag is a silent-wrong-tool bug aimed the other
 * way. */
static void opt_env(const char *var, const char *flag, const char *flagval,
                    const char *envval)
{
    const char *cur = y264_env(var);
    if (cur && strcmp(cur, envval)) {
        LOGF(LOG_WARN, "y264: warning: %s=%s in the environment overrides "
                "%s %s\n", var, cur, flag, flagval);
        return;
    }
    setenv(var, envval, 1);
}

/* Which rate-control mode a flag selects. --pass is not one of these: it is not
 * a mode of its own on the command line, it composes with --bitrate, which is
 * its target. */
enum { RC_ARG_NONE = 0, RC_ARG_QP, RC_ARG_BITRATE, RC_ARG_CRF };

static const char *rc_arg_mode_name(int m)
{
    switch (m) {
    case RC_ARG_QP:      return "constant QP";
    case RC_ARG_BITRATE: return "ABR";
    case RC_ARG_CRF:     return "CRF";
    default:             return "";
    }
}

#if !Y264_DEV_KNOBS
#include "knob_names.h"
extern char **environ;
/* A release build would ignore most Y264_* knobs, and an A/B run against it
 * would then measure the default under the arm's name; refuse instead. The two
 * memory bounds are read by the CLI in every build. */
static int refuse_ignored_knobs(void)
{
    int n = 0;
    for (char **e = environ; *e; e++) {
        const char *eq = strchr(*e, '=');
        size_t len = eq ? (size_t)(eq - *e) : strlen(*e);
        for (size_t k = 0; k < sizeof y264_knob_names / sizeof *y264_knob_names; k++) {
            const char *name = y264_knob_names[k];
            if (strlen(name) != len || strncmp(*e, name, len))
                continue;
            if (!y264_env(name) && strcmp(name, "Y264_MAX_INPUT_MB") &&
                strcmp(name, "Y264_STREAM_WINDOW")) {
                fprintf(stderr, "y264: %s is set, and this build ignores it\n", name);
                n++;
            }
            break;
        }
    }
    if (n)
        fprintf(stderr, "y264: unset %s, or use a -Ddev_knobs=true build\n",
                n > 1 ? "them" : "it");
    return n;
}
#endif

/* the output's last bytes land at the close: a full disk or a closed pipe
 * there fails the run like any other write, said once */
static int close_out(FILE *out, int rc)
{
    int bad = ferror(out);
    bad |= out == stdout ? fflush(out) != 0 : fclose(out) != 0;
    if (bad && !rc) {
        fprintf(stderr, "y264: error writing the output stream\n");
        rc = 1;
    }
    return rc;
}

static int cli_main(int argc, char **argv)
{
    const char *in_path = NULL;
    const char *out_path = "-";
    const char *preset = NULL;
    const char *recon_path = NULL;
    int out_depth = -1;                 /* --output-depth; -1 = follow the input */
    int qp = -1;
    int keyint = -1;
    int keyint_min = -1;
    int scenecut = 0;               /* 0 = leave the param default alone */
    int threads = -1;
    int hw = 0, hw_strict = 0;              /* --hw off|auto|videotoolbox, --hw-strict */
    int bframes = -1;
    int nref = -1;
    int rc_lookahead = -1;
    int sync_lookahead = 0;         /* 0 = leave the param default (auto) alone */
    int badapt = -1;
    float psy_rd = -1.f;
    float psy_trellis = -1.f;
    int trellis_opt = -1;
    const char *tune = NULL;
    int sar_num = 0, sar_den = 0, level_idc = 0;
    int direct = -1;
    int me_method = -1;                             /* -1 = unset -> follow preset (i.e. YAH264_ME_AUTO) */
    int no_mixed_refs = 0;                          /* --no-mixed-refs */
    int subme = -1, subpel = -2;                    /* unset -> the preset's values */
    int partitions = YAH264_PART_AUTO;              /* unset -> derived; see the header */
    int b_preme_skip = -1, p_part_gate = -1, rd_surv_rank = -1;   /* -1 = unset -> the preset's */
    int lr_settle = -1, lr_subgate = -1, mbt_depfloor = -1;       /* same convention */
    int b_intra_band = -1, b8_band = -1;                          /* same convention */
    int no_mbtree = -1;                             /* same convention */
    int cabac = -1;                                 /* -1 = unset -> CABAC (the reference encoder's medium default) */
    int transform8x8 = -1;                          /* -1 = unset -> on (the reference encoder's medium default) */
    int no_sei = 0;                                 /* --no-sei suppresses the settings SEI */
    /* The literals that became parameters (A-plumb). -1/-999 = unset, so the
 * param defaults stand; every other value is a real one the user asked for. */
    int deblock_on = -1, deblock_a = 0, deblock_b = 0, deblock_set = 0;
    int b_pyramid = -1, weightb = -1, weightp = -2;   /* -2 = unset, -1 = off */
    int constrained_intra = 0;
    int chroma_qp_offset = YAH264_CQP_AUTO;
    int qp_min = 0, qp_max = 0, qp_step = 0;
    double vbv_init = 0.0;
    double crf_max = 0.0, ratetol = 0.0;        /* both zero-as-unset (see yah264_param_t) */
    int mvrange = 0, sps_id = 0, slices = 1;
    const char *profile = NULL;     /* --profile: constrains AND validates */
    int aud = 0, pic_struct = 0, frame_packing = -1, alt_transfer = 0;
    int cll_max = 0, cll_avg = 0, overscan = 0, video_format = -1;
    int stitchable = 0, fake_interlaced = 0, open_gop = 0, intra_refresh = 0;
    int nal_hrd = 0, filler = 0;    /* 0 = follow --nal-hrd (cbr pads, else not) */
    /* PAFF: 0 = not asked for, 1 = --tff, 2 = --bff, -1 = --no-interlaced (an
     * interlaced Y4M is coded as frames anyway). g_y4m_interlace carries what
     * the input header said, which is what decides when nothing was asked. */
    int interlaced = 0;
    int mastering_set = 0;
    int raw_in = 0, raw_w = 0, raw_h = 0, raw_csp = YAH264_CSP_I420;
    int raw_fps_n = 0, raw_fps_d = 0, raw_depth = 8;
    long seek_frames = 0;
    unsigned mast_prim[6] = {0}, mast_wp[2] = {0}, mast_max = 0, mast_min = 0;
    int cqm = 0;                                    /* 0 = flat, 1 = JVT default */
    struct cqm_cli cqmc;                            /* --cqm4* / --cqm8* lists */
    memset(&cqmc, 0, sizeof cqmc);
    memset(cqmc.w4, 16, sizeof cqmc.w4);
    memset(cqmc.w8, 16, sizeof cqmc.w8);
    const char *cqmfile = NULL;
    int bitrate = 0;
    double crf = 0.0;                               /* rate factor, 0 = unset */
    int vbv_maxrate = 0, vbv_bufsize = 0;
    int pass = 0;                                   /* 2-pass: 1 or 2, 0 = off */
    const char *stats_path = "yah264.stats";
    float aq_strength = -1.f;   /* -1 = unset: auto-default per RC mode below */
    int abr_model = 0;          /* --abr-model rf opts into the rate-factor allocator */
    long max_frames = 0;
    /* The rate-control mode flags in the order they were given, so the last one
 * can win and the ones it beat can be named. */
    struct { const char *flag, *val; int mode; } rc_arg[8];
    int n_rc_arg = 0, rc_mode = RC_ARG_NONE;
    /* Called with i already advanced onto the value, so argv[i-1] is the flag. */
#define RC_SEEN(m) do {                                                       \
        rc_mode = (m);                                                        \
        if (n_rc_arg < (int)(sizeof rc_arg / sizeof *rc_arg)) {               \
            rc_arg[n_rc_arg].flag = argv[i - 1];                              \
            rc_arg[n_rc_arg].val  = argv[i];                                  \
            rc_arg[n_rc_arg++].mode = (m);                                    \
        }                                                                     \
    } while (0)

    int b_bias = 0;
    int lag_threads = 0;
    for (int i = 1; i < argc; i++) {
        argv[i] = (char *)short_alias(argv[i]);
        if (!strcmp(argv[i], "--input-y4m") && i + 1 < argc)
            in_path = argv[++i];
        else if ((!strcmp(argv[i], "-o") || !strcmp(argv[i], "--output")) && i + 1 < argc)
            out_path = argv[++i];
        else if (!strcmp(argv[i], "--preset") && i + 1 < argc)
            preset = argv[++i];
        else if (!strcmp(argv[i], "--range") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcasecmp(v, "full") || !strcasecmp(v, "pc") || !strcasecmp(v, "jpeg")) g_vs.full_range = 1;
            else if (!strcasecmp(v, "limited") || !strcasecmp(v, "tv") || !strcasecmp(v, "mpeg")) g_vs.full_range = 0;
            else { fprintf(stderr, "y264: --range expects full or limited\n"); return 2; }
            g_vs_set = 1;
        }
        else if ((!strcmp(argv[i], "--colorprim") || !strcmp(argv[i], "--transfer") ||
                  !strcmp(argv[i], "--colormatrix")) && i + 1 < argc) {
            const char *opt = argv[i], *v = argv[++i];
            int code = colour_code(opt, v);
            if (code < 0) {
                fprintf(stderr, "y264: %s: unknown value '%s' (an H.273 code 0..255, or a name "
                        "such as bt709, bt2020, %s; see docs/options.md)\n", opt, v,
                        !strcmp(opt, "--transfer") ? "smpte2084, arib-std-b67"
                        : !strcmp(opt, "--colormatrix") ? "bt2020nc, bt2020c" : "smpte432");
                return 2;
            }
            colour_reserved_warn(opt, code);
            if (!strcmp(opt, "--colorprim")) g_vs.primaries = code;
            else if (!strcmp(opt, "--transfer")) g_vs.transfer = code;
            else g_vs.matrix = code;
            g_vs_set = 1;
        }
        else if (!strcmp(argv[i], "--chromaloc") && i + 1 < argc) {
            g_vs.chroma_loc = (int)opt_int("--chromaloc", argv[++i], 0, 5);
            g_vs_set = 1;
        }
        else if (!strcmp(argv[i], "--qp") && i + 1 < argc) {
            qp = (int)opt_int("--qp", argv[++i], 0, 51);
            RC_SEEN(RC_ARG_QP);
        }
        else if (!strcmp(argv[i], "--bitrate") && i + 1 < argc) {
            bitrate = (int)opt_int("--bitrate", argv[++i], 1, INT_MAX);
            RC_SEEN(RC_ARG_BITRATE);
        }
        else if (!strcmp(argv[i], "--crf") && i + 1 < argc) {
            /* rc.rf is a real rate factor, so this could pass the parsed value
 * straight through. It rounds to tenths first on purpose: that is
 * the CLI's documented granularity, and dropping it would move the
 * bits for any --crf carrying more than one decimal. Ask via the API
 * for finer.
 *
 * The domain starts above 0 because rf = 0 is "CRF unarmed" in the
 * param struct, not the reference encoder's lossless --crf 0, which is not
 * implemented here. Accepting it would silently encode at CQP. */
            crf = lround(opt_num("--crf", argv[++i], 0.1, 51.0) * 10.0) / 10.0;
            RC_SEEN(RC_ARG_CRF);
        }
        else if (!strcmp(argv[i], "--vbv-maxrate") && i + 1 < argc)
            vbv_maxrate = (int)opt_int("--vbv-maxrate", argv[++i], 0, INT_MAX);
        else if (!strcmp(argv[i], "--vbv-bufsize") && i + 1 < argc)
            vbv_bufsize = (int)opt_int("--vbv-bufsize", argv[++i], 0, INT_MAX);
        else if (!strcmp(argv[i], "--pass") && i + 1 < argc)
            pass = (int)opt_int("--pass", argv[++i], 1, 3);
        else if (!strcmp(argv[i], "--stats") && i + 1 < argc)
            stats_path = argv[++i];
        else if (!strcmp(argv[i], "--keyint") && i + 1 < argc)
            keyint = (int)opt_int("--keyint", argv[++i], 1, INT_MAX);
        else if (!strcmp(argv[i], "--min-keyint") && i + 1 < argc)
            keyint_min = (int)opt_int_auto("--min-keyint", argv[++i], 0, INT_MAX, 0);
        /* the reference encoder spells "off" as --scenecut 0; the param struct spells it with a
 * negative, because 0 is "unset" for every knob in it. Fold here. */
        else if (!strcmp(argv[i], "--scenecut") && i + 1 < argc) {
            scenecut = (int)opt_int("--scenecut", argv[++i], INT_MIN, INT_MAX);
            if (scenecut <= 0) scenecut = YAH264_SCENECUT_OFF;
        }
        else if (!strcmp(argv[i], "--cut-split")) g_cut_split = 1;
        else if (!strcmp(argv[i], "--shot-table")) { g_shot_table = 1; g_cut_split = 1; }
        else if (!strcmp(argv[i], "--shot-crf")) { g_shot_crf = 1; g_cut_split = 1; }
        else if (!strcmp(argv[i], "--scan-in") && i + 1 < argc) g_scan_in = argv[++i];
        else if (!strcmp(argv[i], "--scan-out") && i + 1 < argc) g_scan_out = argv[++i];
        else if (!strcmp(argv[i], "--plan") && i + 1 < argc) { g_plan_cli = 1; if (parse_plan(argv[++i]) < 0) return 2; }
        else if (!strcmp(argv[i], "--zones") && i + 1 < argc) { g_zones_cli = 1; if (parse_zones_arg(argv[++i]) < 0) return 2; }
        else if (!strcmp(argv[i], "--qpfile") && i + 1 < argc) { if (parse_qpfile(argv[++i]) < 0) return 2; }
        else if (!strcmp(argv[i], "--gop-threads") && i + 1 < argc) g_gop_threads = (int)opt_int("--gop-threads", argv[++i], 1, 64);
        else if (!strcmp(argv[i], "--segment-out") && i + 1 < argc) g_segment_out = argv[++i];
        else if (!strcmp(argv[i], "--frame-stats") && i + 1 < argc) g_frame_stats = argv[++i];
        else if (!strcmp(argv[i], "--control") && i + 1 < argc) { if (parse_control_file(argv[++i]) < 0) return 2; }
        else if (!strcmp(argv[i], "--control-fd") && i + 1 < argc) g_control_fd = (int)opt_int("--control-fd", argv[++i], 0, 1 << 20);
        else if (!strcmp(argv[i], "--control-out") && i + 1 < argc) g_control_out = argv[++i];
        else if (!strcmp(argv[i], "--no-scenecut"))
            scenecut = YAH264_SCENECUT_OFF;
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
            threads = (int)opt_int_auto("--threads", argv[++i], 0, INT_MAX, 0);
        else if (!strcmp(argv[i], "--hw") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "off")) hw = YAH264_HW_OFF;
            else if (!strcmp(v, "auto")) hw = YAH264_HW_AUTO;
            else if (!strcmp(v, "videotoolbox") || !strcmp(v, "vt")) hw = YAH264_HW_VIDEOTOOLBOX;
            else { fprintf(stderr, "y264: unknown --hw '%s' (off, auto, videotoolbox)\n", v); return 2; }
        }
        else if (!strcmp(argv[i], "--hw-strict")) hw_strict = 1;
        else if (!strcmp(argv[i], "--bframes") && i + 1 < argc)
            bframes = (int)opt_int("--bframes", argv[++i], 0, INT_MAX);
        else if (!strcmp(argv[i], "--ref") && i + 1 < argc)
            /* 0 references is not a picture-coding structure. Refused here:
 * accepted, it would fail the `>= 1` test at apply time and leave the
 * preset's value standing, so --ref 0 would encode at ref 3 and say
 * nothing. */
            nref = (int)opt_int("--ref", argv[++i], 1, INT_MAX);
        else if (!strcmp(argv[i], "--cabac"))
            cabac = 1;
        else if (!strcmp(argv[i], "--cavlc"))
            cabac = 0;
        else if (!strcmp(argv[i], "--transform-8x8"))
            transform8x8 = 1;
        else if (!strcmp(argv[i], "--no-transform-8x8"))
            transform8x8 = 0;
        else if (!strcmp(argv[i], "--partitions") && i + 1 < argc)
            partitions = opt_partitions(argv[++i]);
        else if (!strcmp(argv[i], "--b-preme-skip") && i + 1 < argc)
            b_preme_skip = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-b-preme-skip"))
            b_preme_skip = 0;
        else if (!strcmp(argv[i], "--p-part-gate") && i + 1 < argc)
            p_part_gate = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-p-part-gate"))
            p_part_gate = 0;
        else if (!strcmp(argv[i], "--b-intra-band") && i + 1 < argc)
            b_intra_band = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-b-intra-band"))
            b_intra_band = 0;
        else if (!strcmp(argv[i], "--b8-band") && i + 1 < argc)
            b8_band = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-b8-band"))
            b8_band = 0;
        else if (!strcmp(argv[i], "--rd-surv-rank") && i + 1 < argc)
            rd_surv_rank = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lr-settle") && i + 1 < argc)
            lr_settle = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-lr-settle"))
            lr_settle = 0;
        else if (!strcmp(argv[i], "--lr-subgate") && i + 1 < argc)
            lr_subgate = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-lr-subgate"))
            lr_subgate = 0;
        else if (!strcmp(argv[i], "--mbt-depfloor") && i + 1 < argc)
            mbt_depfloor = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-mbt-depfloor"))
            mbt_depfloor = 0;
        else if (!strcmp(argv[i], "--no-sei"))
            no_sei = 1;
        /* --- the literals that became flags (A-plumb) --- */
        /* the reference encoder's spelling: two se(v) offsets, each -6..6, separated by a colon.
 * They are the DIV2 values the slice header carries, so the filter offset
 * the decoder applies is twice what is typed -- the reference encoder's numbers port. */
        else if (!strcmp(argv[i], "--deblock") && i + 1 < argc) {
            const char *v = argv[++i]; char *sep = NULL;
            long a = strtol(v, &sep, 10);
            long b = (sep && *sep == ':') ? strtol(sep + 1, &sep, 10) : a;
            if (v == sep || (sep && *sep) || a < -6 || a > 6 || b < -6 || b > 6) {
                fprintf(stderr, "y264: --deblock expects A:B, each -6..6 (got '%s')\n", v);
                return 2;
            }
            deblock_on = 1; deblock_a = (int)a; deblock_b = (int)b; deblock_set = 1;
        }
        else if (!strcmp(argv[i], "--no-deblock"))
            deblock_on = 0;
        else if (!strcmp(argv[i], "--b-pyramid") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "none")) b_pyramid = 0;
            else if (!strcmp(v, "normal")) b_pyramid = 1;
            else if (!strcmp(v, "strict")) {
                fprintf(stderr, "y264: --b-pyramid strict is not implemented "
                        "(none, normal)\n");
                return 2;
            } else {
                fprintf(stderr, "y264: unknown --b-pyramid '%s' (none, normal)\n", v);
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--weightb")) weightb = 1;
        else if (!strcmp(argv[i], "--no-weightb")) weightb = 0;
        /* 0 is a real value here and the struct spells unset as 0, so the CLI
 * carries the reference's number and maps 0 onto the off value. */
        else if (!strcmp(argv[i], "--weightp") && i + 1 < argc) {
            int v = (int)opt_int("--weightp", argv[++i], 0, 2);
            weightp = v ? v : YAH264_WEIGHTP_OFF;
        }
        else if (!strcmp(argv[i], "--constrained-intra")) constrained_intra = 1;
        else if (!strcmp(argv[i], "--chroma-qp-offset") && i + 1 < argc)
            chroma_qp_offset = (int)opt_int("--chroma-qp-offset", argv[++i], -12, 12);
        else if (!strcmp(argv[i], "--qpmin") && i + 1 < argc)
            qp_min = (int)opt_int("--qpmin", argv[++i], 0, 51);
        else if (!strcmp(argv[i], "--qpmax") && i + 1 < argc)
            qp_max = (int)opt_int("--qpmax", argv[++i], 1, 51);
        else if (!strcmp(argv[i], "--qpstep") && i + 1 < argc)
            qp_step = (int)opt_int("--qpstep", argv[++i], 1, 51);
        else if (!strcmp(argv[i], "--vbv-init") && i + 1 < argc)
            vbv_init = opt_num("--vbv-init", argv[++i], 0.0, 1000000.0);
        else if (!strcmp(argv[i], "--crf-max") && i + 1 < argc)
            crf_max = opt_num("--crf-max", argv[++i], 1.0, 51.0);
        /* `inf` spelled out, because it is the value that means "no correction"
 * and a number large enough to mean the same thing is a guess about the
 * arithmetic rather than a statement about the encode. */
        else if (!strcmp(argv[i], "--ratetol") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "inf") || !strcmp(v, "INF") || !strcmp(v, "infinite")) ratetol = HUGE_VAL;
            else ratetol = opt_num("--ratetol", v, 0.001, 1000.0);
        }
        else if (!strcmp(argv[i], "--mvrange") && i + 1 < argc)
            mvrange = (int)opt_int("--mvrange", argv[++i], 32, 8192);
        else if (!strcmp(argv[i], "--sps-id") && i + 1 < argc)
            sps_id = (int)opt_int("--sps-id", argv[++i], 0, 31);
        else if (!strcmp(argv[i], "--slices") && i + 1 < argc)
            slices = (int)opt_int("--slices", argv[++i], 1, 256);
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc)
            profile = argv[++i];
        /* --- stream-level signalling. None of it moves a sample. --- */
        else if (!strcmp(argv[i], "--aud")) aud = 1;
        else if (!strcmp(argv[i], "--pic-struct")) pic_struct = 1;
        else if (!strcmp(argv[i], "--fake-interlaced")) fake_interlaced = 1;
        else if (!strcmp(argv[i], "--tff")) interlaced = 1;
        else if (!strcmp(argv[i], "--bff")) interlaced = 2;
        else if (!strcmp(argv[i], "--no-interlaced")) interlaced = -1;
        else if (!strcmp(argv[i], "--stitchable")) stitchable = 1;
        else if (!strcmp(argv[i], "--nal-hrd") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "none")) nal_hrd = 0;
            else if (!strcmp(v, "vbr")) nal_hrd = YAH264_NAL_HRD_VBR;
            else if (!strcmp(v, "cbr")) nal_hrd = YAH264_NAL_HRD_CBR;
            else {
                fprintf(stderr, "y264: --nal-hrd expects none, vbr or cbr\n");
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--filler")) filler = 1;
        else if (!strcmp(argv[i], "--no-filler")) filler = YAH264_FILLER_OFF;
        else if (!strcmp(argv[i], "--open-gop")) open_gop = g_open_gop = 1;
        else if (!strcmp(argv[i], "--no-open-gop")) open_gop = g_open_gop = 0;
        else if (!strcmp(argv[i], "--intra-refresh")) intra_refresh = 1;
        /* --- verbosity, input geometry and the input-side window --- */
        else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose"))
            g_log = LOG_DEBUG;
        else if (!strcmp(argv[i], "--quiet")) g_log = LOG_WARN;
        else if (!strcmp(argv[i], "--no-progress")) g_no_progress = 1;
        else if (!strcmp(argv[i], "--log-level") && i + 1 < argc) {
            /* No "none": an error still prints at every level, because a run
 * that fails in silence is worse than a noisy one, and a level that
 * promised silence and did not deliver it would be a lie. */
            static const char *L[] = { "", "error", "warning", "info", "debug" };
            const char *v = argv[++i];
            int lv = -1;
            for (int k = 1; k < 5; k++) if (!strcmp(v, L[k])) lv = k;
            if (lv < 0 && v[0] >= '1' && v[0] <= '4' && !v[1]) lv = v[0] - '0';
            if (lv < 0) {
                fprintf(stderr, "y264: --log-level expects error, warning, info "
                        "or debug (or 1..4)\n");
                return 2;
            }
            g_log = lv;
        }
        else if (!strcmp(argv[i], "--input-raw") && i + 1 < argc) {
            in_path = argv[++i];
            raw_in = 1;
        }
        else if (!strcmp(argv[i], "--input-res") && i + 1 < argc) {
            const char *v = argv[++i]; char *sep = NULL;
            long w = strtol(v, &sep, 10);
            long h = (sep && (*sep == 'x' || *sep == 'X')) ? strtol(sep + 1, &sep, 10) : 0;
            if (w <= 0 || h <= 0 || (sep && *sep)) {
                fprintf(stderr, "y264: --input-res expects WxH (e.g. 352x288)\n");
                return 2;
            }
            raw_w = (int)w; raw_h = (int)h;
        }
        /* The chroma format AND the sample depth, because raw input has no Y4M
 * C tag to carry either and there is deliberately no --input-depth: the
 * depth belongs with the format, exactly as the C tag spells it. The
 * i-prefixed and bare forms are both taken, and so is the p10 suffix. */
        else if (!strcmp(argv[i], "--input-csp") && i + 1 < argc) {
            const char *v = argv[++i];
            if (*v == 'i') v++;
            const char *suf = strstr(v, "p1");
            if (!strncmp(v, "420", 3)) raw_csp = YAH264_CSP_I420;
            else if (!strncmp(v, "422", 3)) raw_csp = YAH264_CSP_I422;
            else if (!strncmp(v, "444", 3)) raw_csp = YAH264_CSP_I444;
            else {
                fprintf(stderr, "y264: --input-csp expects i420, i422 or i444, "
                        "each optionally with a p10 suffix (got '%s')\n", v);
                return 2;
            }
            raw_depth = suf ? atoi(suf + 1) : 8;
            if (raw_depth != 8 && raw_depth != 10) {
                fprintf(stderr, "y264: --input-csp: only 8-bit and p10 are built "
                        "(got %d-bit)\n", raw_depth);
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--input-range") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcasecmp(v, "full") || !strcasecmp(v, "pc")) { g_vs.full_range = 1; g_vs_set = 1; }
            else if (!strcasecmp(v, "limited") || !strcasecmp(v, "tv")) { g_vs.full_range = 0; g_vs_set = 1; }
            else { fprintf(stderr, "y264: --input-range expects full or limited\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) {
            const char *v = argv[++i]; char *sep = NULL;
            long n = strtol(v, &sep, 10);
            long d = 1;
            if (sep && (*sep == '/' || *sep == ':')) d = strtol(sep + 1, &sep, 10);
            else if (sep && *sep == '.') {           /* 23.976 and friends */
                double f = atof(v);
                n = lround(f * 1000.0); d = 1000; sep = NULL;
            }
            if (n <= 0 || d <= 0 || (sep && *sep)) {
                fprintf(stderr, "y264: --fps expects N, N/D or a decimal (got '%s')\n", v);
                return 2;
            }
            raw_fps_n = (int)n; raw_fps_d = (int)d;
        }
        else if (!strcmp(argv[i], "--max-memory") && i + 1 < argc)
            g_max_mem_mb = opt_int("--max-memory", argv[++i], 1, LONG_MAX >> 20);
        else if (!strcmp(argv[i], "--seek") && i + 1 < argc)
            g_seek_frames = seek_frames = opt_int("--seek", argv[++i], 0, LONG_MAX);
        /* the reference encoder's spelling: left,top,right,bottom in LUMA samples. */
        else if (!strcmp(argv[i], "--crop-rect") && i + 1 < argc) {
            const char *v = argv[++i];
            int l, t, r, b;
            char tail;
            if (sscanf(v, "%d,%d,%d,%d%c", &l, &t, &r, &b, &tail) != 4 ||
                l < 0 || t < 0 || r < 0 || b < 0) {
                fprintf(stderr, "y264: --crop-rect expects left,top,right,bottom "
                        "in luma samples (got '%s')\n", v);
                return 2;
            }
            g_crop_l = l; g_crop_t = t; g_crop_r = r; g_crop_b = b;
        }
        else if (!strcmp(argv[i], "--frame-packing") && i + 1 < argc)
            frame_packing = (int)opt_int("--frame-packing", argv[++i], 0, 7);
        else if (!strcmp(argv[i], "--alternative-transfer") && i + 1 < argc) {
            const char *v = argv[++i];
            /* undef is the reference CLI's default here and means no SEI,
             * not an SEI that says "unspecified" */
            int code = !strcasecmp(v, "undef") ? 0 : colour_code("--transfer", v);
            if (code < 0) {
                fprintf(stderr, "y264: --alternative-transfer: unknown value '%s' "
                        "(an H.273 code, or the names --transfer takes)\n", v);
                return 2;
            }
            alt_transfer = code;
        }
        else if (!strcmp(argv[i], "--overscan") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "undef")) overscan = 0;
            else if (!strcmp(v, "show")) overscan = 1;
            else if (!strcmp(v, "crop")) overscan = 2;
            else { fprintf(stderr, "y264: --overscan expects undef, show or crop\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--videoformat") && i + 1 < argc) {
            static const char *VF[] = { "component", "pal", "ntsc", "secam", "mac", "undef" };
            const char *v = argv[++i];
            video_format = -1;
            for (int k = 0; k < 6; k++) if (!strcmp(v, VF[k])) video_format = k;
            if (video_format < 0) {
                fprintf(stderr, "y264: --videoformat expects component, pal, ntsc, "
                        "secam, mac or undef\n");
                return 2;
            }
        }
        /* the reference encoder's spellings, parsed by the library so the
         * ffmpeg wrapper validates them the same way */
        else if ((!strcmp(argv[i], "--cll") || !strcmp(argv[i], "--mastering-display")) &&
                 i + 1 < argc) {
            const char *opt = argv[i], *v = argv[++i];
            char why[256];
            yah264_param_t t;
            memset(&t, 0, sizeof t);
            int r = !strcmp(opt, "--cll") ? yah264_param_parse_cll(&t, v, why, sizeof why)
                                          : yah264_param_parse_mastering(&t, v, why, sizeof why);
            if (r < 0) {
                fprintf(stderr, "y264: %s %s\n", opt, why);
                return 2;
            }
            if (r > 0)
                fprintf(stderr, "y264: warning: %s %s\n", opt, why);
            if (!strcmp(opt, "--cll")) {
                cll_max = t.cll_max; cll_avg = t.cll_avg;
            } else {
                for (int k = 0; k < 6; k++) mast_prim[k] = t.mastering_prim[k];
                mast_wp[0] = t.mastering_wp[0]; mast_wp[1] = t.mastering_wp[1];
                mast_max = t.mastering_max; mast_min = t.mastering_min;
                mastering_set = 1;
            }
        }
        else if (!strcmp(argv[i], "--cqm") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "jvt")) cqm = 1;
            else if (!strcmp(v, "flat")) cqm = 0;
            else { fprintf(stderr, "y264: --cqm expects flat|jvt\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--cqmfile") && i + 1 < argc)
            cqmfile = argv[++i];
        else if (!strncmp(argv[i], "--cqm", 5) && isdigit((unsigned char)argv[i][5]) && i + 1 < argc) {
            int r = cqm_apply_opt(&cqmc, argv[i] + 2, argv[i + 1]);
            if (r < 0) return 2;
            if (r == 0) {
                fprintf(stderr, "y264: unknown option %s (--cqm4, --cqm8, --cqm4i, --cqm4p, "
                        "--cqm8i, --cqm8p, --cqm4iy, --cqm4ic, --cqm4py, --cqm4pc, "
                        "--cqm8iy, --cqm8py)\n", argv[i]);
                return 2;
            }
            i++;
        }
        else if (!strcmp(argv[i], "--abr-model") && i + 1 < argc) {
            const char *m = argv[++i];
            /* "x264" is an accepted alias of "rf", kept working for existing   [x264-ok]
 * scripts; it is not advertised. */
            if (!strcmp(m, "rf") || !strcmp(m, "x264")) abr_model = 1;   /* x264-ok */
            else if (!strcmp(m, "default")) abr_model = 0;
            else { fprintf(stderr, "y264: --abr-model expects 'default' or 'rf'\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--aq-strength") && i + 1 < argc)
            aq_strength = (float)opt_num("--aq-strength", argv[++i], 0.0, 100.0);
        else if (!strcmp(argv[i], "--rc-lookahead") && i + 1 < argc)
            rc_lookahead = (int)opt_int("--rc-lookahead", argv[++i], 0, INT_MAX);
        /* the reference encoder spells "no lead" as --sync-lookahead 0; the param struct spells
 * it with a negative, the same split as --scenecut above. */
        else if (!strcmp(argv[i], "--sync-lookahead") && i + 1 < argc) {
            /* auto is the param default, which this variable spells as 0 */
            const char *v = argv[++i];
            if (!strcmp(v, "auto")) sync_lookahead = 0;
            else {
                sync_lookahead = (int)opt_int("--sync-lookahead", v, 0, INT_MAX);
                if (sync_lookahead == 0) sync_lookahead = YAH264_SYNC_LOOKAHEAD_OFF;
            }
        }
        else if (!strcmp(argv[i], "--b-adapt") && i + 1 < argc)
            badapt = (int)opt_int("--b-adapt", argv[++i], 0, 2);
        else if (!strcmp(argv[i], "--b-bias") && i + 1 < argc)
            b_bias = (int)opt_int("--b-bias", argv[++i], -100, 100);
        else if (!strcmp(argv[i], "--lag-threads") && i + 1 < argc)
            lag_threads = (int)opt_int("--lag-threads", argv[++i], 0, INT_MAX);
        else if (!strcmp(argv[i], "--psy-rd") && i + 1 < argc)
            psy_rd = (float)opt_num("--psy-rd", argv[++i], 0.0, 100.0);
        else if (!strcmp(argv[i], "--psy-trellis") && i + 1 < argc)
            psy_trellis = (float)opt_num("--psy-trellis", argv[++i], 0.0, 100.0);
        else if (!strcmp(argv[i], "--trellis") && i + 1 < argc)
            trellis_opt = (int)opt_num("--trellis", argv[++i], 0, 2);
        /* --nr: the library reads its strengths from the environment at open
 * (src/encoder/nr.h), which keeps yah264_param_t's layout; the flag
 * writes it, and wins over whatever the caller's environment held. */
        else if ((!strcmp(argv[i], "--nr") || !strcmp(argv[i], "--nr-intra") ||
                  !strcmp(argv[i], "--nr-inter")) && i + 1 < argc) {
            const char *flag = argv[i];
            char buf[16];
            snprintf(buf, sizeof buf, "%ld", opt_int(flag, argv[++i], 0, 2000));
            if (strcmp(flag, "--nr-inter")) setenv("Y264_NR_INTRA", buf, 1);
            if (strcmp(flag, "--nr-intra")) setenv("Y264_NR_INTER", buf, 1);
        }
        /* --mcstf: same route as --nr (src/encoder/mcstf.h) */
        else if (!strcmp(argv[i], "--mcstf"))
            setenv("Y264_MCSTF", "1", 1);
        else if (!strcmp(argv[i], "--no-mcstf"))
            setenv("Y264_MCSTF", "0", 1);
        else if (!strcmp(argv[i], "--mcstf-range") && i + 1 < argc) {
            char buf[16];
            snprintf(buf, sizeof buf, "%ld", opt_int("--mcstf-range", argv[++i], 1, 4));
            setenv("Y264_MCSTF_RANGE", buf, 1);
        }
        else if (!strcmp(argv[i], "--tune") && i + 1 < argc)
            tune = argv[++i];
        /* Every value is named explicitly: falling back to spatial for
 * anything but the literal "temporal" would let a typo pick the default
 * silently and make a mode we do not implement look accepted. */
        else if (!strcmp(argv[i], "--direct") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "spatial")) direct = YAH264_DIRECT_SPATIAL;
            else if (!strcmp(v, "temporal")) direct = YAH264_DIRECT_TEMPORAL;
            else if (!strcmp(v, "auto")) direct = YAH264_DIRECT_AUTO;
            else {
                fprintf(stderr, "y264: unknown --direct '%s' (spatial, temporal, auto)\n", v);
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--me") && i + 1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "dia")) me_method = YAH264_ME_DIA;
            else if (!strcmp(v, "hex")) me_method = YAH264_ME_HEX;
            else if (!strcmp(v, "umh")) me_method = YAH264_ME_UMH;
            else if (!strcmp(v, "esa")) me_method = YAH264_ME_ESA;
            else if (!strcmp(v, "tesa")) me_method = YAH264_ME_TESA;
            else { fprintf(stderr, "y264: unknown --me '%s' (dia, hex, umh, esa, tesa)\n", v); return 2; }
        }
        else if (!strcmp(argv[i], "--no-mixed-refs"))
            no_mixed_refs = 1;
        /* motion search here scores luma alone, so there is no chroma term to
         * drop: accepted so a command line that carries it still runs, and
         * the stream is the one without it */
        else if (!strcmp(argv[i], "--no-chroma-me"))
            ;
        /* The preset sets subme and a user could not override it, which is the
 * gap most likely to bite: users coming from the reference encoder pin --subme independently of
 * --preset as a matter of routine. The scale is the reference encoder's (higher = more
 * RD, tiers line up) with one hole at 0, where the reference encoder means its FASTEST
 * mode and this library means "unset, use the default 10". Refusing 0
 * is the only reading that cannot silently do the opposite of what was
 * asked. */
        else if (!strcmp(argv[i], "--subme") && i + 1 < argc) {
            if (!strcmp(argv[i + 1], "0")) {
                fprintf(stderr, "y264: --subme 0 is x264's fastest mode but this "   /* x264-ok */
                        "library's \"unset\" (= the slowest, 10); ask for 1\n");
                return 2;
            }
            subme = (int)opt_int("--subme", argv[++i], 1, 11);
        }
        /* No equivalent there: the refinement PATTERN, which the preset ladder
 * moves separately from subme. */
        else if (!strcmp(argv[i], "--subpel") && i + 1 < argc)
            subpel = (int)opt_int("--subpel", argv[++i], 0, 2);
        else if (!strcmp(argv[i], "--merange") && i + 1 < argc) {
            opt_int("--merange", argv[i + 1], 1, 1024);
            opt_env("Y264_UMH_RANGE", argv[i], argv[i + 1], argv[i + 1]);
            i++;
        }
        /* --- the promoted Y264_* knobs, on the --subpel convention: the flag
 * sets the variable the encoder already reads, and the variable still
 * wins if the environment disagrees with the flag. None of these moves
 * a default; each one only makes an existing behaviour reachable
 * without a shell. --- */
        /* the reference encoder's --aq-mode 0 is "AQ off"; the variable behind this flag is a
 * metric selector with no off seat, and 0 resolves to the same encode as
 * 1. Refused rather than accepted, on the --subme 0 precedent: AQ off is
 * spelled --aq-strength 0 here and always has been. */
        else if (!strcmp(argv[i], "--aq-mode") && i + 1 < argc) {
            if (!strcmp(argv[i + 1], "0")) {
                fprintf(stderr, "y264: --aq-mode 0 is x264's \"AQ off\"; here the mode is a "   /* x264-ok */
                        "metric selector and 0 encodes as 1. Spell it --aq-strength 0\n");
                return 2;
            }
            opt_int("--aq-mode", argv[i + 1], 1, 2);
            opt_env("Y264_AQ_MODE", argv[i], argv[i + 1], argv[i + 1]);
            i++;
        }
        else if (!strcmp(argv[i], "--no-mbtree"))
            no_mbtree = 1;
        else if (!strcmp(argv[i], "--mbtree"))
            no_mbtree = 0;
        else if (!strcmp(argv[i], "--no-dct-decimate"))
            opt_env("Y264_DCTDEC", argv[i], "", "0");
        else if (!strcmp(argv[i], "--no-fast-pskip"))
            opt_env("Y264_FAST_PSKIP", argv[i], "", "0");
        else if (!strcmp(argv[i], "--no-asm"))
            opt_env("YAH264_NO_ASM", argv[i], "", "1");
        /* the reference encoder spells this pair as ratios; the allocator behind it reads
 * percentages, so the flag carries the reference encoder's number and converts here. */
        else if ((!strcmp(argv[i], "--ipratio") || !strcmp(argv[i], "--pbratio")) && i + 1 < argc) {
            const char *flag = argv[i];
            double v = opt_num(flag, argv[++i], 1.0, 10.0);
            char b[32];
            snprintf(b, sizeof b, "%g", v * 100.0);
            opt_env(!strcmp(flag, "--ipratio") ? "Y264_TP_IPF" : "Y264_TP_PBF", flag, argv[i], b);
        }
        else if (!strcmp(argv[i], "--cplxblur") && i + 1 < argc) {
            opt_num("--cplxblur", argv[i + 1], 0.0, 999.0);
            opt_env("Y264_TP_CPLXBLUR", argv[i], argv[i + 1], argv[i + 1]);
            i++;
        }
        else if (!strcmp(argv[i], "--qblur") && i + 1 < argc) {
            /* accepted for command-line compatibility only: a quantiser blur
 * after the complexity blur measured no gain on the two-pass band, so
 * the planner has none. */
            opt_num("--qblur", argv[i + 1], 0.0, 999.0);
            LOGF(LOG_WARN, "y264: warning: --qblur is accepted and ignored "
                 "(the two-pass planner has no quantiser blur)\n");
            i++;
        }
        /* the reference encoder's --no-psy is the psy pair set to zero, not a third knob.
 * Spelled as the pair here too, so an explicit --psy-rd anywhere on the
 * line still wins over it exactly as it wins over a --tune. */
        else if (!strcmp(argv[i], "--no-psy")) {
            psy_rd = 0.f;
            psy_trellis = 0.f;
        }
        else if (!strcmp(argv[i], "--qcomp") && i + 1 < argc) {
            opt_num("--qcomp", argv[i + 1], 0.0, 1.0);
            opt_env("Y264_ABR_QCOMP", argv[i], argv[i + 1], argv[i + 1]);
            i++;
        }
        /* The flags take the reference encoder's documented 0..32 values, so
 * existing command lines carry over. Our bias is 32 - the flag; with that,
 * the documented defaults (inter 21, intra 11) land on the biases this
 * encoder already ships, 10.67 and 21.33. */
        else if ((!strcmp(argv[i], "--deadzone-inter") ||
                  !strcmp(argv[i], "--deadzone-intra")) && i + 1 < argc) {
            const char *flag = argv[i];
            int inter = !strcmp(flag, "--deadzone-inter");
            char b[16];
            long v = opt_int(flag, argv[++i], 0, 32);
            snprintf(b, sizeof b, "%ld", 32 - v);
            opt_env(inter ? "Y264_DZ_INTER" : "Y264_DZ_INTRA", flag, argv[i], b);
        }
        else if (!strcmp(argv[i], "--level") && i + 1 < argc) {
            const char *v = argv[++i];
            /* "3.1", "31" or "3": a Table A-1 level, stored as level*10 */
            static const int levels[] = { 10, 11, 12, 13, 20, 21, 22, 30, 31, 32,
                                          40, 41, 42, 50, 51, 52, 60, 61, 62 };
            size_t len = strlen(v);
            level_idc = -1;
            if (len == 1 && isdigit((unsigned char)v[0]))
                level_idc = (v[0] - '0') * 10;
            else if (len == 2 && isdigit((unsigned char)v[0]) && isdigit((unsigned char)v[1]))
                level_idc = (v[0] - '0') * 10 + (v[1] - '0');
            else if (len == 3 && isdigit((unsigned char)v[0]) && v[1] == '.' &&
                     isdigit((unsigned char)v[2]))
                level_idc = (v[0] - '0') * 10 + (v[2] - '0');
            int known = 0;
            for (size_t k = 0; k < sizeof levels / sizeof levels[0]; k++)
                known |= levels[k] == level_idc;
            if (!strcasecmp(v, "1b")) {
                fprintf(stderr, "y264: --level 1b isn't supported; 1.1 is the next level up\n");
                return 2;
            }
            if (!known) {
                fprintf(stderr, "y264: --level '%s' is not an H.264 level (1.0 1.1 1.2 1.3 "
                        "2.0 2.1 2.2 3.0 3.1 3.2 4.0 4.1 4.2 5.0 5.1 5.2 6.0 6.1 6.2)\n", v);
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--sar") && i + 1 < argc) {
            const char *v = argv[++i]; char *sep = NULL;
            long w = strtol(v, &sep, 10);
            long h = (sep && (*sep == ':' || *sep == '/')) ? strtol(sep + 1, NULL, 10) : 0;
            if (w > 0 && h > 0) { sar_num = (int)w; sar_den = (int)h; }
            else { fprintf(stderr, "y264: --sar expects W:H (e.g. 16:11)\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            max_frames = opt_int("--frames", argv[++i], 0, LONG_MAX);
        else if (!strcmp(argv[i], "--dump-recon") && i + 1 < argc)
            recon_path = argv[++i];
        else if (!strcmp(argv[i], "--output-depth") && i + 1 < argc)
            out_depth = opt_int("--output-depth", argv[++i], 8, 10);
        else if (!strcmp(argv[i], "--version")) {
            printf("y264 (yah264) %s%s\n", yah264_version(), Y264_DEV_KNOBS ? " (dev knobs)" : "");
            return 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
                   !strcmp(argv[i], "--longhelp") || !strcmp(argv[i], "--fullhelp")) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "y264: unknown argument '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (!in_path) {
        usage(argv[0]);
        return 2;
    }
#if !Y264_DEV_KNOBS
    if (refuse_ignored_knobs())
        return 2;
#endif
    /* Both write the one zone list, and which of two overlapping sources should
     * win has no answer worth guessing. */
    if (g_zones_cli && g_plan_cli) {
        fprintf(stderr, "y264: --zones and --plan both set zones; give one or the other\n");
        return 2;
    }
    /* before any thread exists, so every one inherits the blocked signals.
     * every run: until the encode starts, the output it made is scratch too */
    clean_start(pass > 0);
    /* pass 2 and 3 open the stats file more than once (the CLI looks for GOP
     * markers before the encoder reads it), and a FIFO or a device has
     * nothing left for the second open, which blocks for good */
    struct stat sst;
    if (pass >= 2 && stat(stats_path, &sst) == 0 && !S_ISREG(sst.st_mode)) {
        fprintf(stderr, "y264: --stats '%s' isn't a regular file, and --pass %d reads "
                "it more than once\n", stats_path, pass);
        return 1;
    }
    /* said here, before the thread choice warns about a file that isn't
     * there or can't be read; pass 3 may start one that isn't there */
    if (pass >= 2) {
        FILE *sf = fopen(stats_path, "r");
        int err = errno;
        if (sf)
            fclose(sf);
        else if (err != ENOENT) {
            fprintf(stderr, "y264: cannot read stats file '%s' (%s)\n", stats_path,
                    strerror(err));
            return 1;
        } else if (pass == 2) {
            fprintf(stderr, "y264: no stats file '%s': pass 2 plans from the records "
                    "pass 1 writes; run pass 1 into it first\n", stats_path);
            return 1;
        }
    }
    /* /dev/stdin and its kin read the descriptor itself, from where it is,
     * as on macOS: a reopen on Linux would start the file over */
    int in_fd = strcmp(in_path, "-") ? name_fd(in_path, -1) : -1;
    int in_dup = in_fd > 0 ? dup(in_fd) : -1;
    FILE *in = !strcmp(in_path, "-") || in_fd == 0 ? stdin
             : in_dup >= 0 ? fdopen(in_dup, "rb") : in_fd > 0 ? NULL : fopen(in_path, "rb");
    if (!in) {
        fprintf(stderr, "y264: cannot open input '%s'\n", in_path);
        return 1;
    }
    if (g_control_out && !g_control_file && g_control_fd < 0) {
        fprintf(stderr, "y264: --control-out records live control events and needs "
                "--control or --control-fd\n");
        return 2;
    }
    if (g_control_file || g_control_fd >= 0) {
        /* live control runs one continuous encoder; these need the per-GOP ones */
        const char *why = hw != YAH264_HW_OFF ? "the hardware encoder (--hw)"
                        : pass > 0 ? "two-pass (--pass)"
                        : g_segment_out ? "--segment-out"
                        : g_shot_crf ? "--shot-crf"
                        : g_shot_table ? "--shot-table"
                        : g_cut_split ? "--cut-split"
                        : g_scan_in || g_scan_out ? "--scan-in and --scan-out"
                        : g_gop_threads > 0 ? "--gop-threads" : NULL;
        if (why) {
            fprintf(stderr, "y264: --control and --control-fd cannot be combined with %s\n", why);
            return 2;
        }
        if (control_fd_open() < 0)
            return 2;
    }
    /* the encoder would write its records over the stream, or either over
     * the input, in whichever order the run reaches them: open, compare,
     * and only then truncate (see files_clash) */
    int to_stdout = !strcmp(out_path, "-");
    if (!to_stdout && out_open(&g_of, out_path, 0) < 0) {
        fprintf(stderr, "y264: cannot open output '%s'\n", out_path);
        return 1;
    }
    if (recon_path && out_open(&g_rf, recon_path, 1) < 0) {
        fprintf(stderr, "y264: cannot open recon '%s'\n", recon_path);
        out_drop(&g_of);
        return 1;
    }
    const char *clash = files_clash(fileno(in), to_stdout ? STDOUT_FILENO : g_of.fd, g_rf.fd,
                                    pass > 0 ? stats_path : NULL);
    if (clash) {
        fprintf(stderr, "y264: %s are the same file; give each its own name\n", clash);
        out_drop(&g_of); out_drop(&g_rf);
        return 2;
    }
    /* stat'ed regular above, when it's there */
    if (pass == 3 && stats_tmp_open(stats_path) != 0) {
        out_drop(&g_of); out_drop(&g_rf);
        return 1;
    }
    if (pass == 3)
        stats_path = g_stats_tmp;
    FILE *out = to_stdout ? stdout : fdopen(g_of.fd, "wb");
    FILE *recon = recon_path ? fdopen(g_rf.fd, "wb") : NULL;
    if (!out || (recon_path && !recon)) {
        fprintf(stderr, "y264: cannot open %s\n", !out ? "the output" : "the recon");
        return 1;
    }

    char line[512];
    int width = 0, height = 0, fps_num = 25, fps_den = 1;
    int y4m_sar_n = 0, y4m_sar_d = 0;               /* 'A' tag; 0:0 = unspecified */
    int csp_ok = 1, csp = YAH264_CSP_I420;         /* default C420 if unspecified */
    int in_depth = 8;                               /* sample bit depth from C tag */

    /* Raw input carries nothing about itself, so every field the Y4M header
 * would have supplied has to be given. There is no sniffing and no
 * guessing: a wrong geometry on raw input does not fail, it encodes
 * garbage, which is exactly the failure a default would cause. */
    if (raw_in) {
        if (raw_w <= 0 || raw_h <= 0) {
            fprintf(stderr, "y264: --input-raw needs --input-res WxH -- raw input "
                    "says nothing about its own geometry\n");
            return 1;
        }
        width = raw_w; height = raw_h; csp = raw_csp;
        g_sub_w = csp == YAH264_CSP_I444 ? 1 : 2;
        g_sub_h = csp == YAH264_CSP_I420 ? 2 : 1;
        fps_num = raw_fps_n > 0 ? raw_fps_n : 25;
        fps_den = raw_fps_d > 0 ? raw_fps_d : 1;
        in_depth = raw_depth;               /* from --input-csp's p10 suffix */
        g_raw_input = 1;
    } else {
    if (raw_w > 0 || raw_fps_n > 0 || raw_csp != YAH264_CSP_I420 || raw_depth != 8) {
        fprintf(stderr, "y264: --input-res, --input-csp and --fps describe RAW "
                "input; a Y4M stream carries its own geometry and this one would "
                "disagree with it. Use --input-raw, or drop them.\n");
        return 1;
    }
    int hlen = read_line(in, line, sizeof(line));
    if (hlen == -3 && !strncmp(line, "YUV4MPEG2", 9)) {
        fprintf(stderr, "y264: the Y4M stream header has no newline in its first %d "
                "bytes: the input is malformed\n", (int)sizeof(line) - 1);
        return 1;
    }
    if (hlen < 0 || strncmp(line, "YUV4MPEG2", 9) != 0) {
        fprintf(stderr, "y264: input is not a Y4M stream\n");
        return 1;
    }
    for (char *tok = strtok(line + 9, " "); tok; tok = strtok(NULL, " ")) {
        switch (tok[0]) {
        case 'W': width = atoi(tok + 1); break;
        case 'H': height = atoi(tok + 1); break;
        case 'F': sscanf(tok + 1, "%d:%d", &fps_num, &fps_den); break;
        case 'A': sscanf(tok + 1, "%d:%d", &y4m_sar_n, &y4m_sar_d); break;
        case 'C':
            /* Accept 420/422/444 (8-bit variants) and their p10/p12 (16-bit LE)
 * forms; the trailing "p<N>" gives the sample depth. */
            if (!strncmp(tok + 1, "420", 3))      { csp = YAH264_CSP_I420; g_sub_w = 2; g_sub_h = 2; }
            else if (!strncmp(tok + 1, "422", 3)) { csp = YAH264_CSP_I422; g_sub_w = 2; g_sub_h = 1; }
            else if (!strncmp(tok + 1, "444", 3)) { csp = YAH264_CSP_I444; g_sub_w = 1; g_sub_h = 1; }
            else csp_ok = 0;
            if (csp_ok) {
                const char *p = strstr(tok + 1, "p1");
                if (p) in_depth = atoi(p + 1);      /* "p10" -> 10, "p12" -> 12 */
            }
            break;
        case 'I':                                   /* interlacing */
            /* It / Ib name a field order, which is exactly what --tff / --bff
             * mean, so the header selects PAFF unless the command line says
             * otherwise. Im is mixed (per-frame) and there is nothing in the
             * header to code it from; It / Ib is the whole supported set. */
            if (tok[1] == 't') g_y4m_interlace = 1;
            else if (tok[1] == 'b') g_y4m_interlace = 2;
            else if (tok[1] != 'p' && tok[1] != '?' && tok[1] != '\0') {
                fprintf(stderr, "y264: Y4M interlace mode I%c is not supported "
                        "(It, Ib and Ip are)\n", tok[1]);
                csp_ok = 0;
            }
            break;
        case 'X':                                   /* extension tags: only the colour range matters */
            if (!strncmp(tok + 1, "COLORRANGE=", 11)) {
                if (!strcmp(tok + 12, "FULL")) g_y4m_full_range = 1;
                else if (!strcmp(tok + 12, "LIMITED")) g_y4m_full_range = 0;
            }
            break;
        default: break;
        }
    }
    }
    if (width <= 0 || height <= 0 || !csp_ok) {
        fprintf(stderr, "y264: unsupported Y4M geometry/colorspace "
                        "(got %dx%d)\n", width, height);
        return 1;
    }
    /* The input's sample width SELECTS the encoder; it no longer refuses one.
     * --output-depth overrides it upward only: 8-bit content can be coded as
     * High 10 (samples upshifted by 2 on the way in), but 10-bit content is
     * not squeezed into an 8-bit encoder, because that is a conversion with a
     * quality decision in it and this CLI has no conversion stage. */
    if (in_depth != 8 && in_depth != 10) {
        fprintf(stderr, "y264: %d-bit input is not supported (8 and 10 are)\n",
                in_depth);
        return 1;
    }
    if (out_depth < 0) out_depth = in_depth;
    if (out_depth != 8 && out_depth != 10) {
        fprintf(stderr, "y264: --output-depth takes 8 or 10, not %d\n", out_depth);
        return 1;
    }
    if (out_depth < in_depth) {
        fprintf(stderr, "y264: --output-depth %d on %d-bit input would have to "
                        "discard samples; convert with ffmpeg first\n",
                out_depth, in_depth);
        return 1;
    }
    g_api = out_depth > 8 ? &api10 : &api8;
    g_in_sample_sz = in_depth > 8 ? 2 : 1;
    g_enc_sample_sz = g_api->depth > 8 ? 2 : 1;
    g_upshift = in_depth == 8 && g_api->depth == 10;

    g_in_w = width;
    g_in_h = height;
    /* --crop-rect narrows the coded picture without narrowing the frame that is
 * read. The offsets have to land on a chroma sample or the chroma plane
 * would be cropped somewhere the luma is not, and the result has to be an
 * even-sized picture because the encoder refuses odd dimensions. Refused
 * rather than rounded: a silently-moved crop window is a crop that did not
 * do what the command line said. */
    if (g_crop_l | g_crop_t | g_crop_r | g_crop_b) {
        int cw = width - g_crop_l - g_crop_r, ch = height - g_crop_t - g_crop_b;
        if (cw <= 0 || ch <= 0) {
            fprintf(stderr, "y264: --crop-rect leaves nothing of a %dx%d input\n",
                    width, height);
            return 1;
        }
        if ((g_crop_l % g_sub_w) || (g_crop_t % g_sub_h) ||
            (g_crop_r % g_sub_w) || (g_crop_b % g_sub_h)) {
            fprintf(stderr, "y264: --crop-rect must be a multiple of %d horizontally "
                    "and %d vertically for this chroma format\n", g_sub_w, g_sub_h);
            return 1;
        }
        if ((cw & 1) || (ch & 1)) {
            fprintf(stderr, "y264: --crop-rect leaves %dx%d; both must be even\n", cw, ch);
            return 1;
        }
        width = cw; height = ch;
    }
    /* --seek drops whole frames off the front of the input. Seek where the
 * input allows it and read-and-discard where it does not, so a pipe still
 * works; the cost of the second form is reading the bytes, which is what a
 * pipe charges for any skip. */
    if (seek_frames > 0) {
        /* Bytes ON DISK, so the input's sample size and not the library's:
 * a skip over an 8-bit file feeding the 10-bit encoder skips one byte
 * per sample, whatever the encoder will expand it to. */
        size_t fy = (size_t)g_in_w * g_in_h * (size_t)g_in_sample_sz;
        size_t fc = (size_t)(g_in_w / g_sub_w) * (g_in_h / g_sub_h) * (size_t)g_in_sample_sz;
        for (long k = 0; k < seek_frames; k++) {
            if (!g_raw_input) {
                int len = read_line(in, line, sizeof(line));
                if (len == -3) {
                    hdr_fail_report(len, k - seek_frames, sizeof line);
                    return 1;
                }
                if (len < 0 || strncmp(line, "FRAME", 5) != 0) {
                    fprintf(stderr, "y264: --seek %ld is past the end of the input "
                            "(%ld frame(s))\n", seek_frames, k);
                    return 1;
                }
            }
            if (fseeko(in, (off_t)(fy + 2 * fc), SEEK_CUR) != 0) {
                char skip[65536];
                size_t left = fy + 2 * fc;
                while (left) {
                    size_t want = left < sizeof skip ? left : sizeof skip;
                    if (fread(skip, 1, want, in) != want) {
                        fprintf(stderr, "y264: --seek %ld is past the end of the "
                                "input\n", seek_frames);
                        return 1;
                    }
                    left -= want;
                }
            } else if (g_raw_input) {
                int c = fgetc(in);
                if (c == EOF) {
                    fprintf(stderr, "y264: --seek %ld is past the end of the input "
                            "(%ld frame(s))\n", seek_frames, k + 1);
                    return 1;
                }
                ungetc(c, in);
            }
        }
        LOGF(LOG_INFO, "y264: skipped %ld input frame(s)\n", seek_frames);
    }

    yah264_param_t param;
    g_api->param_default(&param);
    param.width = width;
    param.height = height;
    param.csp = csp;
    /* E.2.1: GBR (matrix 0) only at 4:4:4. The library refuses it too; said
     * here, the refusal names the option instead of failing the open. */
    if (g_vs_set && g_vs.matrix == 0 && csp != YAH264_CSP_I444) {
        fprintf(stderr, "y264: --colormatrix GBR (0) needs 4:4:4 input; this input is "
                "4:2:%s\n", csp == YAH264_CSP_I422 ? "2" : "0");
        return 2;
    }
    param.timebase.fps_num = fps_num;
    param.timebase.fps_den = fps_den;
    /* with no --preset the bare default is medium with its tool-set (CABAC,
     * ref 3, bframes 3, 8x8dct), close to the reference's medium; aq_strength
     * 0.25 and psy_rd 2.0 differ from it on purpose (params.c). the preset sets
     * subme, subpel, ref and lookahead; an explicit flag overrides it. */
    if (!preset) preset = "medium";
    if (g_api->param_apply_preset(&param, preset) < 0) {   /* owns subme/subpel/ref/lookahead/cabac/tr8/bframes */
        fprintf(stderr, "y264: unknown preset '%s'\n", preset);
        return 1;
    }
    /* Explicit CLI tool flags override the preset (all default to -1 = unset). */
    if (cabac >= 0) param.cabac = cabac;
    if (transform8x8 >= 0) param.transform8x8 = transform8x8;
    if (no_mbtree >= 0) param.no_mbtree = no_mbtree;
    /* Overrides the preset regardless of where it sits on the line, like every
 * other tool flag here. The derived default is left alone when it is not
 * given, so a preset keeps searching exactly what it searched before. */
    if (partitions != YAH264_PART_AUTO) param.partitions = partitions;
    if (b_preme_skip >= 0) {
        param.b_preme_skip = b_preme_skip;
        param.explicit_set |= YAH264_SET_B_PREME_SKIP;
    }
    if (p_part_gate >= 0) param.p_part_gate = p_part_gate;
    if (rd_surv_rank >= 0) param.rd_surv_rank = rd_surv_rank;
    if (lr_settle >= 0) {
        param.lr_settle = lr_settle;
        param.explicit_set |= YAH264_SET_LR_SETTLE;
    }
    if (lr_subgate >= 0) param.lr_subgate = lr_subgate;
    if (mbt_depfloor >= 0) param.mbt_depfloor = mbt_depfloor;
    if (b_intra_band >= 0) param.b_intra_band = b_intra_band;
    if (b8_band >= 0) param.b8_band = b8_band;
    if (qp >= 0)
        param.rc.qp = qp;
    if (keyint > 0)
        param.keyint = keyint;
    if (keyint_min >= 0)
        param.keyint_min = keyint_min;
    if (scenecut != 0)
        param.scenecut = scenecut;
    if (bframes >= 0)
        param.bframes = bframes;
    if (nref >= 1) {
        param.ref = nref;
        param.explicit_set |= YAH264_SET_REF;
    }
    if (me_method >= 0)                             /* --me overrides the preset's ME gate */
        param.me_method = me_method;
    param.no_mixed_refs = no_mixed_refs;
    param.b_bias = b_bias;
    param.lag_threads = lag_threads;
    /* Both override the preset, like every other explicit tool flag. Note that
 * subme is not only an effort dial here: with no --me, the search method
 * follows it (hex below 8, UMH at 8 and above, motion.c:umh_allowed), so
 * --subme 8 changes the algorithm as well as the effort. The reference encoder keeps the two
 * fully independent. Pass --me to pin it. */
    if (subme > 0)
        param.subme = subme;
    if (subpel >= 0)
        param.subpel = subpel;
    /* --cqmfile overrides every other --cqm* option; the per-list options
     * build a custom set from flat, so they do not mix with a named preset. */
    if (cqmfile) {
        if (cqm_read_file(&cqmc, cqmfile) < 0) return 2;
        cqm = YAH264_CQM_CUSTOM;
    } else if (cqmc.set4 || cqmc.set8) {
        if (cqm == YAH264_CQM_JVT) {
            fprintf(stderr, "y264: --cqm jvt and the per-list --cqm4*/--cqm8* options "
                    "do not combine; give every list, or use --cqmfile\n");
            return 2;
        }
        cqm = YAH264_CQM_CUSTOM;
    }
    if (cqm == YAH264_CQM_CUSTOM && cqm_all_flat(&cqmc))
        cqm = YAH264_CQM_FLAT;                      /* the flat stream, byte for byte */
    if (cqm == YAH264_CQM_CUSTOM) {
        memcpy(param.cqm_4x4, cqmc.w4, sizeof param.cqm_4x4);
        memcpy(param.cqm_8x8, cqmc.w8, sizeof param.cqm_8x8);
    }
    param.cqm = cqm;
    if (rc_lookahead >= 0)
        param.rc.lookahead = rc_lookahead;
    /* the library caps the window at 64 frames; say so rather than let a
     * deeper request read as if it ran */
    if (rc_lookahead > 64 && hw == YAH264_HW_OFF)
        fprintf(stderr, "y264: warning: --rc-lookahead %d is above the 64-frame cap; "
                "the window runs at 64\n", rc_lookahead);
    if (badapt >= 0)
        param.badapt = badapt;
    /* --tune sets content-adaptive defaults; explicit --psy-rd/--psy-trellis
 * override it (applied after this block). grain/film enable psy-trellis
 * (AC-energy retention); grain sets psy-rd 1.5, measured as a VMAF-NEG win
 * on heavy grain (park_joy -0.15% / ducks -0.17%) when the default was 1.0;
 * the default is 2.0 now, so for grain it is a cut and has not been
 * re-measured. film leaves psy-rd at the default (lighter grain, not
 * BD-measured; needs a film clip). */
    if (tune) {
        if (!strcmp(tune, "grain")) {
            param.psy_trellis = 1.0f;
            param.psy_rd = 1.5f;
        } else if (!strcmp(tune, "film")) {
            param.psy_trellis = 0.5f;
        } else if (!strcmp(tune, "psnr")) {
            /* optimise for PSNR: no psy shaping, no AQ (both trade PSNR for
 * perceptual quality). Matches the reference encoder --tune psnr. */
            param.psy_rd = 0.f;
            param.psy_trellis = 0.f;
            if (aq_strength < 0.f) aq_strength = 0.f;
        } else if (!strcmp(tune, "ssim")) {
            /* optimise for SSIM: no psy, keep variance-AQ (SSIM rewards the AQ
 * bit redistribution). Matches the reference encoder --tune ssim. */
            param.psy_rd = 0.f;
            param.psy_trellis = 0.f;
        } else if (!strcmp(tune, "zerolatency")) {
            /* low latency: no B-frame reordering, no lookahead, and no
 * lookahead LEAD -- the last one is the only added latency the
 * encoder buffers by default, so a zerolatency tune that left it
 * standing would not be one. The reference encoder's --tune zerolatency sets
 * --sync-lookahead 0 for exactly this reason. */
            if (bframes < 0) param.bframes = 0;
            if (rc_lookahead < 0) param.rc.lookahead = 0;
            if (sync_lookahead == 0) sync_lookahead = YAH264_SYNC_LOOKAHEAD_OFF;
        } else if (!strcmp(tune, "animation")) {
            /* Flat cartoon content is temporally cheap, so it wants B frames and
 * nothing else. This tune used to also raise psy-trellis and lower AQ,
 * copying another encoder's published animation tune, and measured as a
 * coin flip: -3.69% BD-NEG on bbb_720p and +4.47% on sintel_720p, two
 * clips of the same class. Decomposed, the three constants pull in
 * different directions and the sum was content luck:
 *
 *   psy-trellis 0.5   bbb +0.57   sintel +0.00   superseded: the shipped
 *                                                psy lattice already sets
 *                                                more than 0.5 on sintel
 *   aq 0.6            bbb +1.00   sintel +5.93   hurts BOTH
 *   bframes           bbb -3.81   sintel -1.14   the only coherent element
 *
 * So only the B frames survive, and more of them is better: at bframes 7,
 * bbb reads -6.80% and sintel -1.01%, at neutral wall on bbb and 0.945x
 * on sintel. AQ is the axis this "class" actually splits on (aq 0 reads
 * sintel -6.86 against bbb +6.81, a symmetric 13.7-point split), which is
 * a per-content selector question and not a tune constant. */
            if (bframes < 0 && param.bframes < 8) param.bframes += 4;
        } else if (!strcmp(tune, "stillimage")) {
            /* One frame, or a slide: the deblocking filter is smoothing detail
 * that no later picture will predict from, and psy-trellis is what
 * keeps the texture. The three constants are the reference tune's, not
 * measured here -- there is no still-image clip in the corpus and
 * inventing one to fit a tune would measure the clip. Named as
 * borrowed, so nobody reads them as a swept result. */
            if (psy_trellis < 0.f) param.psy_trellis = 0.7f;
            if (aq_strength < 0.f) aq_strength = 1.2f;   /* the local, like psnr/ssim:
                                                         * param.aq_strength is
                                                         * written after this block */
            if (deblock_on < 0) { deblock_on = 1; deblock_a = -3; deblock_b = -3; deblock_set = 1; }
        } else if (!strcmp(tune, "fastdecode")) {
            /* Everything that costs the DECODER, off: no deblocking filter, no
 * CABAC, no weighted prediction. It is a real quality loss on purpose
 * -- the point is a stream a weak decoder can keep up with. Each of
 * the three is an explicit flag now, so this tune is spelled in the
 * same vocabulary a user would type. */
            if (deblock_on < 0) deblock_on = 0;
            if (cabac < 0) param.cabac = 0;
            if (weightb < 0) weightb = 0;
            /* Explicit P weighted prediction is the fourth: it costs the
 * decoder a multiply and an add on every predicted sample, and the
 * tune turns it off with the rest. It also lets the derivation claim
 * Baseline, which is the profile a weak decoder is likeliest to
 * have, so this tune is now the one arrangement that reaches it
 * without naming a profile. */
            if (weightp == -2) weightp = YAH264_WEIGHTP_OFF;
        } else {
            fprintf(stderr, "y264: unknown --tune '%s' "
                    "(grain, film, animation, psnr, ssim, zerolatency, "
                    "stillimage, fastdecode)\n", tune);
            return 2;
        }
    }
    if (sync_lookahead != 0)                    /* explicit flag, or zerolatency */
        param.sync_lookahead = sync_lookahead;
    if (psy_rd >= 0.f)
        param.psy_rd = psy_rd;                  /* explicit knob wins over --tune */
    if (psy_trellis >= 0.f)
        param.psy_trellis = psy_trellis;        /* explicit knob wins over --tune */
    if (trellis_opt >= 0)
        param.trellis = trellis_opt;
    if (psy_trellis > 0.f && param.trellis == 0)
        LOGF(LOG_WARN, "y264: warning: --psy-trellis has no effect at --trellis 0%s\n",
             trellis_opt < 0 ? ", this preset's default; add --trellis 1" : "");
    if (psy_rd > 0.f && param.subme == 1)
        LOGF(LOG_WARN, "y264: warning: --psy-rd has no effect at --subme 1\n");
    if (direct >= 0)
        param.direct = direct;
    /* --- which rate-control mode, when more than one was asked for -----------
 *
 * --qp, --bitrate and --crf each name a mode, and a command line carrying
 * two of them names two. A fixed precedence -- bitrate beats crf beats qp,
 * whatever the order -- applied without a word would make
 * `--crf 23 --bitrate 5000` produce a file byte-identical to plain
 * `--bitrate 5000`, with nothing saying the CRF had been dropped. That trap
 * has cost this project once: a CRF-mode run with no bitrate target was
 * read by our own harness as an ABR undershoot.
 *
 * Two things are wrong there and they are separable. The silence is the
 * bug; the precedence is a disagreement. The reference encoder resolves the same clash by
 * letting the LAST flag on the command line win (each of its rc options
 * assigns i_rc_method as it is parsed), so under a fixed precedence
 * identical command lines would choose different modes on the two encoders
 * with no diagnostic on either.
 *
 * Both are handled the same way: the reference encoder's last-flag-wins, and say what was
 * dropped. Matching rather than erroring is the deliberate half:
 *
 * - It is the direction the API enums take too.
 * - Appending a flag to override an earlier one is how last-wins is used
 * on purpose, by every wrapper script that has a base argument list and
 * a per-run tail. An error would break that pattern, and it would break
 * this repo's own scripts/w2_canary.sh, which appends --crf/--bitrate to
 * a base line carrying --qp 26.
 * - Nothing that runs stops running, so exit codes are unchanged.
 *
 * So `--bitrate X --crf Y` is CRF, and `--crf Y --qp Z` and
 * `--bitrate X --qp Z` are constant QP. Each of those prints the warning
 * below, so the bits move only where the user is told they moved.
 *
 * --pass is not in the contest. It is not a mode on the command line, it is
 * a mode plus a stats round-trip whose target is --bitrate; 2-pass CRF is
 * not implemented here, so a --crf given alongside it is genuinely dropped
 * and says so. */
    {
        /* Under --pass the target IS --bitrate, so a --bitrate is not a loser. */
        int winner = pass > 0 ? RC_ARG_BITRATE : rc_mode;
        for (int a = 0; a < n_rc_arg; a++) {
            if (rc_arg[a].mode == winner) continue;
            /* A repeat of the same flag is not a clash; last-wins is the whole
 * point of writing it twice. Only a DIFFERENT mode is dropped. */
            int shadowed = 0;
            for (int b = a + 1; b < n_rc_arg; b++)
                if (rc_arg[b].mode == rc_arg[a].mode) shadowed = 1;
            if (shadowed) continue;
            /* --qp is the one loser that is not thrown away: rc.qp seeds the
 * encoder's base QP in every mode. Saying "dropped" there would be
 * a different silent-behaviour bug, in a warning. */
            const char *effect = rc_arg[a].mode == RC_ARG_QP
                               ? "still sets only the base QP" : "is dropped";
            if (pass > 0)
                LOGF(LOG_WARN, "y264: warning: %s %s %s -- --pass %d targets "
                        "--bitrate (2-pass CRF is not implemented)\n",
                        rc_arg[a].flag, rc_arg[a].val, effect, pass);
            else
                LOGF(LOG_WARN, "y264: warning: %s %s %s -- %s %s came later and "
                        "selects %s (last rate-control flag wins, as in x264)\n",   /* x264-ok */
                        rc_arg[a].flag, rc_arg[a].val, effect,
                        rc_arg[n_rc_arg - 1].flag, rc_arg[n_rc_arg - 1].val,
                        rc_arg_mode_name(winner));
        }
    }
    if (pass > 0) {
        param.rc.method = YAH264_RC_2PASS;
        param.rc.pass = pass;
        param.rc.stats = stats_path;
        if (bitrate > 0) param.rc.bitrate = bitrate;   /* target for pass 2 */
    } else if (rc_mode == RC_ARG_BITRATE) {
        param.rc.method = YAH264_RC_ABR;
        param.rc.bitrate = bitrate;
        param.rc.abr_model = abr_model;
    } else if (rc_mode == RC_ARG_CRF) {
        param.rc.method = YAH264_RC_CRF;
        param.rc.rf = crf;
    }
    /* the aq default is off at pure cqp (byte identity) and 0.25 otherwise;
     * an explicit --aq-strength, 0 included, always wins. it isn't the
     * reference's 1.0 because under the absolute aq anchor this knob scales
     * the offsets' distance from the anchor, not just their spread around
     * the frame mean, so the same number means a stronger field here. */
    if (aq_strength < 0.f)
        aq_strength = (param.rc.method != YAH264_RC_CQP) ? 0.25f : 0.f;
    param.aq_strength = aq_strength;
    if (no_sei) param.sei = 0;
    /* SAR: an explicit --sar wins; else carry the Y4M 'A' tag through to the
 * VUI (the reference encoder's output carries it the same way). A0:0 stays "unspecified". */
    param.sar_num = sar_num > 0 ? sar_num : y4m_sar_n;
    param.sar_den = sar_num > 0 ? sar_den : y4m_sar_d;
    param.level_idc = level_idc;
    param.rc.vbv_maxrate = vbv_maxrate;
    param.rc.vbv_bufsize = vbv_bufsize;
    param.rc.vbv_init = vbv_init;
    param.crf_max = crf_max;
    param.ratetol = ratetol;
    param.rc.qp_min = qp_min;
    param.rc.qp_max = qp_max;
    param.rc.qp_step = qp_step;
    if (deblock_on >= 0) param.deblock = deblock_on;
    if (deblock_set) {          /* else the library's size-based default stands */
        param.deblock_alpha = deblock_a;
        param.deblock_beta  = deblock_b;
    }
    if (b_pyramid >= 0) param.b_pyramid = b_pyramid;
    if (weightb >= 0) param.weightb = weightb;
    if (weightp != -2) param.weightp = weightp;
    param.constrained_intra = constrained_intra;
    param.chroma_qp_index_offset = chroma_qp_offset;
    param.mvrange = mvrange;
    param.sps_id = sps_id;
    param.slices = slices;
    param.aud = aud;
    param.pic_struct = pic_struct;
    param.nal_hrd = nal_hrd;
    param.filler = filler;
    param.frame_packing = frame_packing;
    param.cll_max = cll_max;
    param.cll_avg = cll_avg;
    param.mastering_set = mastering_set;
    for (int k = 0; k < 6; k++) param.mastering_prim[k] = mast_prim[k];
    param.mastering_wp[0] = mast_wp[0]; param.mastering_wp[1] = mast_wp[1];
    param.mastering_max = mast_max; param.mastering_min = mast_min;
    param.alternative_transfer = alt_transfer;
    param.overscan = overscan;
    param.video_format = video_format;
    param.stitchable = stitchable;
    param.open_gop = open_gop;
    /* Named here as well as refused in the library, because a library refusal
 * reaches the user as "encoder_open failed" and this one has a reason worth
 * printing. */
    if (g_scan_in && g_scan_out) {
        fprintf(stderr, "y264: --scan-in and --scan-out together would rewrite the scan "
                "with itself; give one\n");
        return 2;
    }
    if ((g_scan_in || g_scan_out) && recon_path) {
        fprintf(stderr, "y264: --scan-in/--scan-out have no pre-scan to use under "
                "--dump-recon, which encodes serially without --cut-split\n");
        return 2;
    }
    if (open_gop && stitchable) {
        fprintf(stderr, "y264: --open-gop and --stitchable contradict each other: "
                "--stitchable promises a cut point at every keyframe, and open GOP "
                "is the decision that a keyframe is not one\n");
        return 2;
    }
    param.fake_interlaced = fake_interlaced;
    /* An interlaced Y4M says which field comes first; --tff / --bff override it,
     * --no-interlaced refuses to field-code at all. */
    /* Where the field order came from decides what a conflict with it means.
     * ASKED means --tff / --bff on the command line: this encode was told to
     * field-code, so anything field coding cannot do with it is a refusal.
     * The Y4M's own It / Ib tag is not a request, it is a property of the
     * input, so a command line that names something field coding cannot do
     * keeps what it named and says out loud that the field order went unused.
     * Same rule --profile follows for a preset's tools against a named one. */
    int fld_asked = interlaced > 0;
    if (interlaced == 0) interlaced = g_y4m_interlace;
    param.interlaced = interlaced > 0 ? interlaced : 0;
    if (param.interlaced) {
        char hbuf[128];
        const char *why = NULL;
        if (param.csp != YAH264_CSP_I420) why = "is 4:2:0 only";
        else if (hw) why = "has no path through the hardware backend (--hw)";
        else if (param.height % 4) {
            /* The vertical crop counts in double units once the sequence may
 * carry fields, so a height that is not a multiple of 4 cannot be
 * cropped back to itself. */
            snprintf(hbuf, sizeof hbuf, "needs a height that is a multiple "
                     "of 4, and this one is %d", param.height);
            why = hbuf;
        }
        if (why && fld_asked) {
            fprintf(stderr, "y264: field coding refused: it %s. Drop that "
                    "or drop --tff/--bff\n", why);
            return 2;
        }
        if (why) {
            fprintf(stderr, "y264: the input declares a field order, but "
                    "field coding %s -- coding frames instead. --tff or --bff "
                    "makes this a refusal; --no-interlaced silences it\n", why);
            param.interlaced = 0;
        }
    }
    g_field_coded = param.interlaced != 0;
    if (fake_interlaced && !param.interlaced && (param.height % 4)) {
        fprintf(stderr, "y264: --fake-interlaced needs a height that is a "
                "multiple of 4 (got %d), for the same reason --tff does\n",
                param.height);
        return 2;
    }
    /* --profile does two things, and which one it does depends on where the
 * conflicting tool came from. A tool the PRESET chose is narrowed in
 * silence, because "--preset medium --profile baseline" is a reasonable
 * thing to type and the preset is a default, not a request. A tool YOU
 * named is refused, because narrowing it would encode something other than
 * what the command line says. The library then re-checks the result
 * against the content, which the CLI cannot see the whole of here. */
    if (profile) {
        static const struct {
            const char *name; int idc, cabac_ok, b_ok, t8_ok, cqm_ok, maxcf;
        } PROF[] = {
            /*                        cabac  B   8x8  cqm  max chroma_format_idc */
            { "baseline", 66,            0,  0,   0,   0,  1 },
            { "main",     77,            1,  1,   0,   0,  1 },
            { "high",    100,            1,  1,   1,   1,  1 },
            { "high10",  110,            1,  1,   1,   1,  1 },
            { "high422", 122,            1,  1,   1,   1,  2 },
            { "high444", 244,            1,  1,   1,   1,  3 },
            { NULL, 0, 0, 0, 0, 0, 0 }
        };
        int pi = -1;
        for (int i = 0; PROF[i].name; i++)
            if (!strcmp(profile, PROF[i].name)) pi = i;
        if (pi < 0) {
            fprintf(stderr, "y264: unknown --profile '%s' (baseline, main, high, "
                    "high10, high422, high444)\n", profile);
            return 2;
        }
        int cf = csp == YAH264_CSP_I444 ? 3 : csp == YAH264_CSP_I422 ? 2 : 1;
        if (cf > PROF[pi].maxcf) {
            fprintf(stderr, "y264: --profile %s cannot code %s input\n",
                    profile, cf == 3 ? "4:4:4" : "4:2:2");
            return 2;
        }
#define PROF_REFUSE(what) do {                                               \
            fprintf(stderr, "y264: --profile %s forbids %s; drop the flag " \
                    "or raise the profile\n", profile, (what));               \
            return 2;                                                        \
        } while (0)
        if (!PROF[pi].cabac_ok) {
            if (cabac == 1) PROF_REFUSE("CABAC");
            param.cabac = 0;
        }
        if (!PROF[pi].b_ok) {
            if (bframes > 0) PROF_REFUSE("B frames");
            param.bframes = 0;
        }
        if (!PROF[pi].t8_ok) {
            if (transform8x8 == 1) PROF_REFUSE("the 8x8 transform");
            param.transform8x8 = 0;
        }
        if (!PROF[pi].cqm_ok && cqm) PROF_REFUSE(cqm == YAH264_CQM_JVT ? "--cqm jvt" : "custom quant matrices");
        param.profile_idc = PROF[pi].idc;
    }
#undef PROF_REFUSE
    if (qp_min && qp_max && qp_min > qp_max) {
        fprintf(stderr, "y264: --qpmin %d is above --qpmax %d\n", qp_min, qp_max);
        return 2;
    }
    /* what the HRD cannot hold, refused before any output exists (the library
     * refuses the same for API callers) */
    if (nal_hrd) {
        int forced = 0, zq = 0;
        for (int i = 0; i < g_nforces; i++) forced |= g_forces[i].qp >= 0;
        for (int i = 0; i < g_nzones; i++) zq |= (g_zones[i].flags & YAH264_ZONE_QP) != 0;
        int qcap = qp_max > 0 && qp_max < 51;
        if (crf_max > 0.0 || qcap || forced || zq) {
            fprintf(stderr, "y264: --nal-hrd cannot be combined with %s: it holds the QP under "
                    "what the buffer may need, and the stream would fail its own declaration\n",
                    crf_max > 0.0 ? "--crf-max" : qcap ? "--qpmax under 51"
                    : forced ? "a forced qpfile QP" : "a --zones q= zone");
            if (out != stdout) out_forget(&g_of, out);
            return 2;
        }
        double fps = param.timebase.fps_num > 0 && param.timebase.fps_den > 0
                   ? (double)param.timebase.fps_num / param.timebase.fps_den : 0.0;
        double br = ceil((double)param.rc.vbv_maxrate * 1000.0 / 64.0) * 64.0;
        double cpb = ceil((double)param.rc.vbv_bufsize * 1000.0 / 16.0) * 16.0;
        /* a field is a picture: under --tff/--bff the period is a field's */
        double pic = fps > 0.0 ? br / (param.interlaced ? 2.0 * fps : fps) : 0.0;
        if (nal_hrd == YAH264_NAL_HRD_CBR && fps > 0.0 && cpb <= pic) {
            fprintf(stderr, "y264: --nal-hrd cbr needs a buffer larger than one picture period "
                    "of arrival (%.0f bits, a field's under --tff/--bff); --vbv-bufsize gives %.0f\n",
                    pic, cpb);
            if (out != stdout) out_forget(&g_of, out);
            return 2;
        }
    }
    /* --nal-hrd and --keyint 1 with a VBV run one continuous encoder (see the
 * path choice below), and these options exist only on the per-GOP path */
    int vbv_k1 = param.keyint == 1 && param.rc.vbv_maxrate > 0 && param.rc.vbv_bufsize > 0;
    if ((nal_hrd || vbv_k1)
        && (g_cut_split || g_shot_table || g_shot_crf || g_segment_out)) {
        fprintf(stderr, "y264: %s cannot be combined with %s: it runs one "
                "continuous encoder, and that option needs the per-GOP encoders\n",
                nal_hrd ? "--nal-hrd" : "--keyint 1 with a VBV",
                g_shot_crf ? "--shot-crf" : g_shot_table ? "--shot-table"
                : g_cut_split ? "--cut-split" : "--segment-out");
        if (out != stdout) out_forget(&g_of, out);
        return 2;
    }
    /* --intra-refresh. Everything it cannot run with is named here, because
 * the library's own refusal reaches the user as "encoder_open failed". B
 * frames are the one a preset or tune turns on by itself, so an unset
 * --bframes simply becomes 0; asked for by name, they are refused. */
    if (intra_refresh) {
        const char *why = NULL;
        if (bframes > 0) why = "B frames; drop --bframes or set it to 0";
        else if (open_gop) why = "--open-gop, a different random-access scheme";
        else if (g_cut_split || g_shot_table || g_shot_crf)
            why = "--cut-split, --shot-table and --shot-crf, which split the stream "
                  "at keyframes it does not have";
        else if (hw != YAH264_HW_OFF) why = "--hw, which has no intra refresh";
        else if (param.interlaced) why = "field coding";
        else if (stitchable) why = "--stitchable, which promises a cut point at every keyframe";
        if (why) {
            fprintf(stderr, "y264: --intra-refresh cannot be combined with %s\n", why);
            return 2;
        }
        if (param.bframes > 0)
            LOGF(LOG_INFO, "y264: --intra-refresh codes P frames only: "
                 "--bframes %d becomes 0\n", param.bframes);
        param.bframes = 0;
        if (scenecut > 0)
            LOGF(LOG_WARN, "y264: warning: --scenecut is ignored under "
                 "--intra-refresh, which places no keyframe at a cut\n");
        param.intra_refresh = 1;
    }

    /* -v / --log-level debug: what the command line actually resolved to, in
 * one line, before anything is encoded. This is the level's whole content
 * today, and it is the useful part -- most "why is it doing that" questions
 * are answered by seeing the resolved preset, mode and geometry rather than
 * by more output during the encode. */
    char partbuf[32];
    /* the values the software encoder runs with, size defaults applied. Under
 * --hw the hardware ignores them, so they're left out; a --hw auto that
 * falls back to software still prints the unsized values. */
    yah264_param_t shown = param;
    if (hw == YAH264_HW_OFF)
        yah264_param_size_defaults(&shown);
    LOGF(LOG_DEBUG,
         "y264: resolved: %dx%d %s in, %dx%d coded%s, %d/%d fps, preset %s%s%s, "
         "subme %d ref %d bframes %d %s, partitions %s, %s, keyint %d, threads %d\n",
         g_in_w, g_in_h,
         param.csp == YAH264_CSP_I444 ? "4:4:4" : param.csp == YAH264_CSP_I422 ? "4:2:2" : "4:2:0",
         param.width, param.height,
         (g_crop_l | g_crop_t | g_crop_r | g_crop_b) ? " (cropped)" : "",
         param.timebase.fps_num, param.timebase.fps_den, preset,
         tune ? " tune " : "", tune ? tune : "",
         param.subme > 0 ? param.subme : 10, shown.ref, param.bframes,
         param.cabac ? "cabac" : "cavlc",
         part_str(yah264_partitions_resolved(&shown), partbuf, sizeof partbuf),
         param.rc.method == YAH264_RC_CRF   ? "crf"
       : param.rc.method == YAH264_RC_ABR   ? "abr"
       : param.rc.method == YAH264_RC_2PASS ? "multi-pass" : "cqp",
         param.keyint, threads >= 0 ? threads : 0);

    /* GOP-parallel path (unless a recon dump is requested, which is serial). */
    int nthreads = threads >= 0 ? threads : param.threads;
    /* Ask the library what auto means rather than the OS. Both used to answer
     * "every online core" independently, which is the shape of a constant that
     * drifts: the moment one side learns something about asymmetric cores the
     * other is silently a different encoder. */
    g_threads_auto = nthreads <= 0;
    if (nthreads <= 0) nthreads = g_api->threads_auto();
    if (nthreads < 1) nthreads = 1;
    /* one-pass ABR and a pass-2 VBV carry follow the GOP-worker count */
    if (g_threads_auto && nthreads > Y264_AUTO_LAG_REF && param.rc.bitrate > 0 &&
        (param.rc.method != YAH264_RC_2PASS ||
         (param.rc.vbv_maxrate > 0 && param.rc.vbv_bufsize > 0)))
        nthreads = Y264_AUTO_LAG_REF;
    /* auto writes a Y264_AUTO_LAG_REF budget's bytes; GOP workers get their share */
    if (g_threads_auto && nthreads > Y264_AUTO_LAG_REF && param.lag_threads == 0) {
        g_lag_ref = Y264_AUTO_LAG_REF;
        param.lag_threads = Y264_AUTO_LAG_REF;
    }
    param.threads = nthreads;   /* let the library see the RESOLVED request --
 * stq keys on threads==1 (worker params inherit
 * this; only frame_threads is per-worker) */
    /* Route every non-recon encode through the GOP-parallel path, even at one
 * thread: it encodes each GOP with its own encoder (per-GOP frame_num/POC).
 * Byte-identity across thread counts is NOT claimed; see the note on
 * encode_threaded above. The streaming serial
 * path stays only for --dump-recon, whose continuous stream is self-consistent
 * with its own recon and drives the conformance gate. */
    /* 4:2:2 and 4:4:4 ride it too. The only thing that ever excluded them was
 * the reader's frame store -- a hardcoded y + 2*(W/2)*(H/2) allocation and a
 * hardcoded YAH264_CSP_I420 handed to the encoder -- while the encoder
 * itself codes all three formats through I/P/B on both entropy coders. So
 * the limit was the CLI's, and professional/mezzanine 4:2:2 work paid for it
 * with a single-threaded encode of correct output. */
    /* 2-pass rides it too (Y264_2PASS_MT=0 to opt out). The reason it would
 * otherwise be excluded is real -- see the round-trip note above
 * encode_threaded -- and it is answered by splitting the stats file per GOP,
 * not by deleting the term. Pass 2 needs a stats file that a threaded pass 1 wrote: without
 * the GOP markers there is nothing to split on, so it stays serial, which is
 * also what keeps a serial pass 1 feeding a serial pass 2 unchanged. */
    int tp_mt = param.rc.method != YAH264_RC_2PASS;
    if (param.rc.method == YAH264_RC_2PASS) {
        const char *ev = y264_env("Y264_2PASS_MT");
        tp_mt = (!ev || atoi(ev)) && param.rc.stats
             && (pass < 2 || tp_stats_have_markers(param.rc.stats));
    }
    /* The modes that need one continuous encoder, after every rule above
 * that can choose the per-GOP path, so none of those can undo them. Each
 * is said out loud when there is more than one thread to spend, except
 * under --hw, whose own block says --threads is ignored. */
    /* --intra-refresh has no keyframe after the first, so no GOP boundary to
 * split the encode at: one instance, and the threads go to its wavefront
 * and lookahead. */
    if (intra_refresh) {
        tp_mt = 0;
        if (nthreads > 1 && !recon_path && hw == YAH264_HW_OFF)
            LOGF(threads > 1 ? LOG_WARN : LOG_INFO,
                 "y264: %s--intra-refresh is one sequence with no keyframes to split "
                 "at, so the %d threads run the row wavefront of one encoder instead "
                 "of parallel GOPs\n", threads > 1 ? "warning: " : "", nthreads);
    }
    int ctl_on = g_control_file || g_control_fd >= 0;
    /* an event names an input frame of the whole stream, and the ledger it
     * retargets is one encoder's: one continuous instance */
    if (ctl_on) {
        tp_mt = 0;
        if (nthreads > 1 && !recon_path)
            LOGF(LOG_INFO, "y264: live control runs one continuous encoder, so the %d threads "
                 "run its row wavefront and lookahead instead of parallel GOPs\n", nthreads);
    }
    /* a per-GOP join starts from an assumed buffer level, and one-frame GOPs
 * under a VBV and a declared HRD have no room for it to be wrong: they run
 * one encoder, its threads on the row wavefront */
    int one_enc = vbv_k1 || nal_hrd;
    if (one_enc) {
        tp_mt = 0;
        if (nthreads > 1 && !recon_path && hw == YAH264_HW_OFF)
            LOGF(LOG_INFO, "y264: %s runs one continuous encoder, so the %d threads "
                 "run its row wavefront instead of parallel GOPs\n",
                 nal_hrd ? "--nal-hrd" : "--keyint 1 with a VBV", nthreads);
    }
    /* Whatever is left that forces the serial path is a --threads the encode
 * cannot honour. Dropped in silence that means asking for 18 and getting 1,
 * with nothing to tell it apart from a slow machine. Name the condition.
 *
 * Only when the user asked explicitly for more than one thread. Unset means
 * "auto, every core", which is not a user asking for anything, and warning on
 * it would fire on all 252 --dump-recon runs of the conformance gate. */
    if (threads > 1 && (recon_path || (!tp_mt && !intra_refresh && !one_enc && !ctl_on))) {
        /* Ordered by what actually decided it, not by what is also true: with
 * Y264_2PASS_MT=0 set on a pass 2 whose stats file IS marked, blaming
 * the markers would be a confident wrong answer. */
        const char *mt_ev = y264_env("Y264_2PASS_MT");
        const char *why =
            recon_path                ? "--dump-recon needs one continuous "
                                        "self-consistent recon stream, which per-GOP "
                                        "encoders cannot produce"
          : (mt_ev && !atoi(mt_ev))   ? "Y264_2PASS_MT=0 pins two-pass to the serial path"
          : !param.rc.stats           ? "two-pass has no --stats path to split per GOP"
          : param.rc.pass >= 2 && access(param.rc.stats, R_OK) != 0
                                      ? "this pass's stats file isn't there to split per GOP"
          : param.rc.pass >= 2 && !tp_stats_have_records(param.rc.stats)
                                      ? "this pass's stats file holds no records to split"
          :                             "this pass's stats file has no GOP markers to "
                                        "split on, so a serial pass wrote it";
        LOGF(LOG_WARN, "y264: warning: --threads %d cannot be honoured, "
                "encoding serially: %s\n", threads, why);
    }
    if (hw != YAH264_HW_OFF) {
        /* docs/hardware-mode.md: one block at open naming the options
 * the user set that the hardware does not honour, from the one table in
 * src/hw/vt_map.c; nothing on defaults. */
        int n = 0;
        for (int i = 1; i < argc; i++) {
            enum y264_hw_class c = y264_hw_option_class(argv[i], NULL);
            n += c == Y264_HW_IGNORED || c == Y264_HW_APPROX;
        }
        if (n) {
            fprintf(stderr, "y264: hw: %d option(s) not honoured as given by the hardware encoder:\n", n);
            for (int i = 1; i < argc; i++) {
                const char *note = NULL;
                enum y264_hw_class c = y264_hw_option_class(argv[i], &note);
                if (c == Y264_HW_IGNORED || c == Y264_HW_APPROX)
                    fprintf(stderr, "y264: hw:   %s (%s%s%s)\n", argv[i],
                            c == Y264_HW_IGNORED ? "ignored" : "approximated",
                            note ? ": " : "", note ? note : "");
            }
            if (hw_strict) { fprintf(stderr, "y264: hw: --hw-strict: refusing\n"); return 2; }
        }
        if (recon_path) {
            fprintf(stderr, "y264: hw: --dump-recon has no reconstruction to dump in hardware mode\n");
            return 2;
        }
        tp_mt = 0;                              /* the hardware has its own parallelism */
    }
    /* the outputs are cut only once the encode starts (out_cut, here on the
     * serial path and inside encode_threaded on the per-GOP one): a run
     * refused before that leaves an existing file as it was, and main
     * removes one it made */
    if (!recon_path && tp_mt) {
        int rc = encode_threaded(&param, in, out, max_frames, nthreads);
        if (rc != Y264_GO_SERIAL) {
            if (g_force_reject) {
                if (g_force_reject_base > 0)
                    fprintf(stderr, "y264: --qpfile: refused inside the GOP starting at input frame %d; "
                                    "add that to the frame number above\n", g_force_reject_base);
                fprintf(stderr, "y264: --qpfile: the encode was refused, the output is incomplete\n");
                rc = 1;
            } else if (g_gop_encode_err) {
                fprintf(stderr, "y264: an encode inside a GOP failed; the output is incomplete\n");
                rc = 1;
            }
            if (in != stdin) fclose(in);
            /* a clean end with nothing to code never reached the cut */
            if (rc == 0 && out_cut() != 0)
                rc = 1;
            /* the stats recheck stopped it, or a refusal came before the
             * cut: only files this run made go */
            if ((rc == 2 || !g_out_begun) && out != stdout) {
                out_forget(&g_of, out);
                return rc;
            }
            return close_out(out, rc);
        }
        if (threads > 1)
            LOGF(LOG_WARN, "y264: warning: --threads %d cannot be honoured, "
                 "encoding serially: --open-gop is one encoder instance for the "
                 "whole stream and the GOP schedule needs a frame count this "
                 "input does not carry; encode from a file\n", threads);
    }

    int scratch = stats_is_tmp(param.rc.stats);     /* pass 3 makes or rewrites its copy */
    if (scratch) clean_hold();
    yah264_encoder_t *enc = g_api->encoder_open_hw(&param, hw);
    if (scratch) clean_release();
    if (enc && param.rc.method == YAH264_RC_2PASS && param.rc.pass != 2
        && stats_now_clash(param.rc.stats)) {
        g_api->encoder_close(enc);
        out_forget(&g_of, out != stdout ? out : NULL);  /* only files this run made go */
        out_forget(&g_rf, recon);
        return 2;
    }
    apply_video_signal(enc);
    if (!enc) {
        fprintf(stderr, "y264: encoder_open failed\n");
        return 1;
    }
    /* The serial path is one instance over the whole stream, so the plan and
 * the frame file reach it unrebased. They were reaching it not at all: this
 * path is what --dump-recon and every unsplittable input take, and a --plan
 * on it was silently dropped. */
    apply_zones(enc, 0, INT_MAX);
    apply_forces(enc, 0, INT_MAX, 0, NULL);
    if (g_force_reject)
        return 1;
    /* a --control log is checked by the encoder before the outputs are cut,
     * so a refused one leaves them as they were */
    if (control_start_file(enc) < 0) {
        g_api->encoder_close(enc);
        out_forget(&g_of, out != stdout ? out : NULL);  /* only files this run made go */
        out_forget(&g_rf, recon);
        return 2;
    }
    if (out_cut() != 0) {
        g_api->encoder_close(enc);
        return 1;
    }
    if (strcmp(g_api->encoder_backend(enc), "yah264"))
        LOGF(LOG_INFO, "y264: encoder: %s\n", g_api->encoder_backend(enc));
    else
        LOGF(LOG_INFO, "y264: cpu features: %s\n", g_api->cpu_features());

    /* The recon is the CODED picture, so the dump carries the cropped geometry
 * and not the input's. */
    struct recon_dump rdump = { param.width, param.height, NULL, 0, 0 };
    if (recon)
        g_api->set_recon_cb(enc, recon_dump_cb, &rdump);

    /* The INPUT frame in SAMPLES, which is what a read consumes. --crop-rect
 * makes the CODED picture smaller than this, and the encoder is shown a
 * window into the buffer rather than a smaller buffer. The buffer is sized
 * by the LIBRARY's sample size, which is what an upshifting read expands
 * into; read_plane consumes g_in_sample_sz bytes per sample. */
    size_t y_size = (size_t)g_in_w * g_in_h;
    size_t c_size = (size_t)(g_in_w / g_sub_w) * (g_in_h / g_sub_h);
    size_t y_bytes = y_size * (size_t)g_enc_sample_sz,
           c_bytes = c_size * (size_t)g_enc_sample_sz;
    /* With the reader on, its ring holds the frames and these stay NULL. A
     * reader that can't start leaves the inline read, which still works. */
    serial_rd_t rd = { .in = in, .max_frames = max_frames, .y_size = y_size,
                       .c_size = c_size, .y_bytes = y_bytes, .c_bytes = c_bytes };
    pthread_t rd_tid;
    int rd_on = nthreads > 1 && serial_rd_start(&rd, &rd_tid) == 0;
    uint8_t *y = NULL, *u = NULL, *v = NULL;
    if (!rd_on) {
        y = malloc(y_bytes); u = malloc(c_bytes); v = malloc(c_bytes);
        if (!y || !u || !v) {
            fprintf(stderr, "y264: out of memory\n");
            return 1;
        }
    }

    yah264_nal_t *nal;
    int count;
    int rc = 0;
    /* --frame-stats on this path too (--dump-recon, an unsplittable input):
     * one instance, so every record is GOP 0 with frames from 0. The
     * by-display cache grows with the frames submitted, since the length of
     * the input may not be known. Declared ahead of every `goto done`, which
     * closes them. */
    FILE *sfst = NULL;
    yah264_frame_stats_t *sst_by = NULL;
    long sst_cap = 0;
    struct fst_carry sst_carry = { 0 };

    if (g_api->encoder_headers(enc, &nal, &count) < 0) {
        fprintf(stderr, "y264: headers failed\n");
        rc = 1;
        goto done;
    }
    for (int i = 0; i < count; i++)
        fwrite(nal[i].payload, 1, nal[i].size, out);

    long frame = 0, returned = 0;
    unsigned bad = 0;
    if (g_frame_stats && hw == YAH264_HW_OFF) {
        sfst = fopen(g_frame_stats, "w");
        if (!sfst) fprintf(stderr, "y264: cannot write --frame-stats %s\n", g_frame_stats);
    }
#define SERIAL_STATS(nal_, cnt_) do { \
        if (control_drain(enc) < 0) { rc = 1; goto done; } \
        if (sfst) { \
            if (sst_cap < frame + 1) { \
                long nc = (frame + 1) * 2; \
                yah264_frame_stats_t *q = realloc(sst_by, (size_t)nc * sizeof *q); \
                if (q) { memset(q + sst_cap, 0, (size_t)(nc - sst_cap) * sizeof *q); sst_by = q; sst_cap = nc; } \
            } \
            if (sst_cap >= frame + 1) \
                frame_stats_emit(sfst, enc, &sst_carry, (nal_), (cnt_), sst_by, (int)sst_cap, 0, 0, \
                                 param.frame_threads > 0 ? param.frame_threads : nthreads); \
            else \
                sst_carry.lost++; \
        } \
    } while (0)
    while (max_frames == 0 || frame < max_frames) {
        uint8_t *fy = y, *fu = u, *fv = v;
        int s;
        if (rd_on) {
            uint8_t *b = NULL;
            s = serial_rd_take(&rd, &b);
            if (s == 1) { fy = b; fu = b + y_bytes; fv = fu + c_bytes; }
        } else {
            s = serial_read_frame(in, y, u, v, y_size, c_size, line, sizeof(line), &bad);
        }
        if (s == 0)
            break;                                  /* clean EOF */
        if (s == -1) {
            fprintf(stderr, "y264: expected FRAME header at frame %ld, got '%s'\n",
                    frame + g_seek_frames, rd_on ? rd.line : line);
            rc = 1;
            goto done;
        }
        if (s == -4) {
            hdr_fail_report(-3, frame, sizeof line);
            rc = 1;
            goto done;
        }
        if (s == -2 || s == -3) {
            read_fail_report(s == -3 ? RP_RANGE : RP_SHORT, rd_on ? rd.bad : bad, frame);
            rc = 1;
            goto done;
        }

        /* --crop-rect is a pointer offset and a smaller width/height over the
 * SAME stride: the frame that was read is the whole input frame, and
 * what the encoder is shown is a window into it. */
        yah264_picture_t pic;
        memset(&pic, 0, sizeof(pic));
        pic.csp = csp;
        pic.width = param.width;
        pic.height = param.height;
        pic.pts = frame;
        /* The crop offset is in SAMPLES and the planes are void*, so the
 * pointer arithmetic is in BYTES and scales with the library's sample
 * size. Strides stay in samples. */
        int cstride = g_in_w / g_sub_w;
        size_t yoff = ((size_t)g_crop_t * g_in_w + g_crop_l) * (size_t)g_enc_sample_sz;
        size_t coff = ((size_t)(g_crop_t / g_sub_h) * cstride + g_crop_l / g_sub_w)
                    * (size_t)g_enc_sample_sz;
        pic.plane[0] = fy + yoff; pic.stride[0] = g_in_w;
        pic.plane[1] = fu + coff; pic.stride[1] = cstride;
        pic.plane[2] = fv + coff; pic.stride[2] = cstride;

        if (control_feed_file(enc) < 0 || control_poll_fd(enc) < 0) {
            rc = 1;
            goto done;
        }
        int bytes = g_api->encoder_encode(enc, &nal, &count, &pic);
        if (rd_on) serial_rd_release(&rd);
        if (bytes < 0) {
            fprintf(stderr, "y264: encode failed on frame %ld\n", frame + g_seek_frames);
            rc = 1;
            goto done;
        }
        progress(frame, max_frames);
        for (int i = 0; i < count; i++) {
            fwrite(nal[i].payload, 1, nal[i].size, out);
            returned += nal[i].type == YAH264_NAL_SLICE || nal[i].type == YAH264_NAL_SLICE_IDR;
        }
        frame++;
        SERIAL_STATS(nal, count);
        if (ferror(out)) {
            fprintf(stderr, "y264: error writing the output stream\n");
            rc = 1;
            goto done;
        }
    }

    for (;;) {                                      /* flush (window + B reorder) */
        int fb = g_api->encoder_encode(enc, &nal, &count, NULL);
        if (fb < 0) {
            fprintf(stderr, "y264: encode failed while flushing; the output is incomplete\n");
            rc = 1;
            break;
        }
        if (fb == 0 && count == 0)
            break;
        for (int i = 0; i < count; i++) {
            fwrite(nal[i].payload, 1, nal[i].size, out);
            returned += nal[i].type == YAH264_NAL_SLICE || nal[i].type == YAH264_NAL_SLICE_IDR;
        }
        SERIAL_STATS(nal, count);
        if (ferror(out)) {
            fprintf(stderr, "y264: error writing the output stream\n");
            rc = 1;
            break;
        }
    }
#undef SERIAL_STATS
    if (control_drain(enc) < 0)
        rc = 1;
    control_file_unlanded();
    if (!rc && control_write_out() < 0)
        rc = 1;
    /* The hardware mode counts what came back, not what went in: the session
 * may drop a frame (docs/hardware-mode.md). One slice per frame
 * there; our own streams can carry several NALs per frame, so the count is
 * only reported for the hardware. */
    if (hw != YAH264_HW_OFF && strcmp(g_api->encoder_backend(enc), "yah264"))
        LOGF(LOG_INFO, "y264: encoded %ld frame(s), %ld returned by the hardware%s\n", frame, returned,
                returned == frame ? "" : " (MISMATCH)");
    else
        LOGF(LOG_INFO, "y264: encoded %ld frame(s)\n", frame);

    if (recon) {                                    /* write recons in display order */
        /* The CODED geometry, which --crop-rect makes smaller than the input's:
 * the recon is the picture the encoder built, not the frame it was
 * handed a window into. */
        int rw = param.width, rh = param.height;
        size_t ys = (size_t)rw * rh, cs = (size_t)(rw / g_sub_w) * (rh / g_sub_h);
        /* The recon is written as woven FRAMES whatever the picture structure
 * was, so the interlace tag describes the field order inside them. */
        fprintf(recon, "YUV4MPEG2 W%d H%d F%d:%d I%c A1:1 %s\n",
                rw, rh, fps_num, fps_den,
                param.interlaced == 1 ? 't' : param.interlaced == 2 ? 'b' : 'p',
                y264_y4m_ctag());
        for (int i = 0; i < rdump.count; i++) {
            if (!rdump.frames[i]) continue;
            fprintf(recon, "FRAME\n");
            fwrite(rdump.frames[i], 1, (ys + 2 * cs) * (size_t)g_enc_sample_sz, recon);
        }
    }

done:
    progress_done();
    if (sfst) fclose(sfst);
    free(sst_by);
    fst_carry_free(&sst_carry);
    if (rd_on && serial_rd_stop(&rd, rd_tid) != 0) {
        /* An error while the reader is inside a read, which on a stalled
         * pipe can last forever. Close everything that doesn't touch the
         * input (the encoder closes a pass-1 stats file) and leave with
         * _exit: fclose(in) would wait on the input's lock, and exit() would
         * tear stdio down under a live read. That skips the atexit hooks,
         * which only the measurement dumps use. Only an error gets here: a
         * clean end leaves the reader stopped at EOF or at max_frames. */
        g_api->encoder_close(enc);
        if (out != stdout) fclose(out); else fflush(out);
        if (recon) fclose(recon);
        stats_tmp_finish(rc ? rc : 1);
        fflush(stderr);
        _exit(rc ? rc : 1);
    }
    for (int i = 0; i < rdump.cap; i++) free(rdump.frames[i]);
    free(rdump.frames);
    free(y); free(u); free(v);
    g_api->encoder_close(enc);
    if (in != stdin) fclose(in);
    rc = close_out(out, rc);
    if (recon) {                        /* a full disk cuts the recon short too */
        int bad = ferror(recon);
        bad |= fclose(recon) != 0;
        if (bad && !rc) {
            fprintf(stderr, "y264: error writing the recon\n");
            rc = 1;
        }
    }
    return rc;
}

int main(int argc, char **argv)
{
    int rc = cli_main(argc, argv);
    if (rc != 0 && !g_out_begun) {
        out_drop(&g_of);
        out_drop(&g_rf);
    }
    return stats_tmp_finish(rc);
}
