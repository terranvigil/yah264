#!/usr/bin/env bash
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# conformance.sh - encode with yah264, decode with an independent decoder, and
# assert the encoder's own reconstruction matches the decoder's output exactly
# (recon-match). This is the Phase 1 gate and runs in CI. ffmpeg's native H.264
# decoder is the default oracle; openh264 and the JVT reference decoder (JM
# ldecod) join it on request.
#
# MORE THAN ONE DECODER, AND WHY. ffmpeg is one implementation, and a recon that
# matches it matches one reading of the specification. YAH264_CONF_DECODERS
# names the set:
#
#   YAH264_CONF_DECODERS="ffmpeg openh264 jm" scripts/conformance.sh --fast
#
# Each decoder runs on every clip it is CAPABLE of, and the run prints what each
# one actually checked -- because the failure mode of a multi-oracle gate is a
# decoder that quietly checks nothing and still reads green. openh264 is the
# narrow one: measured on 2.6.0 it refuses frame_mbs_only_flag == 0 outright,
# writes nothing for 4:2:2 or 4:4:4, and -- the dangerous one -- MIS-DECODES B
# SLICES WHILE EXITING 0, so cells with B frames are skipped by stream property,
# not by trusting its exit status. The JM decodes everything here, interlaced
# included, which is why it is the second oracle for the field-picture work.
# Both binaries come from scripts/fetch_openh264.sh and scripts/fetch_jm.sh;
# neither is vendored.
#
# The encoder is lossy from Phase 1 on, so the decode does not equal the input;
# what must be bit-exact is decode == encoder reconstruction (via --dump-recon).
# Every clip is tested across a range of QPs.
#
# The checks are independent, so they run in parallel (xargs -P). Recon-match
# encodes are pinned to --threads 1 (the encoder defaults to all cores) so the
# job pool, not the encoder, owns the parallelism; the few check_clip_mt cells
# name a small thread count of their own. Synthetic inputs are
# generated once into a cached fixtures dir and reused across runs.
#
# BYTE IDENTITY WITH MORE THAN ONE THREAD IS INFORMATIONAL (owner, 2026-09-25).
# The owner ruled that repeatable byte-exact output is not a requirement for
# threaded encodes, across thread counts or run to run, because enforcing it
# would rule out optimizations. At --threads 1 it IS required: two runs of one
# configuration must match (owner, same day: nothing schedules at one thread,
# so it costs no speed and catches uninitialised reads). The threaded
# identity cells still run and print, as "  INFO" when the two encodes agree
# and "  WARN" when they differ, and none counts toward the pass/fail total.
# A WARN is still a useful lead (an uninitialised read looks exactly like
# this), just not a gate. Everything that compares an encode with its own
# DECODE -- recon-match, recovery points, the threaded streams decoding --
# stays hard: that is conformance and does not depend on determinism. The
# input-layer equivalence cells (--input-raw, --seek, --crop-rect, --ratetol,
# --weightp 1) stay hard at --threads 1, where no scheduling can enter, and
# are informational at higher counts.
#
# Usage: scripts/conformance.sh [--fast] [path/to/yah264]
#   --fast   dev-loop mode: 3 QPs, short corpus, skip the ffprobe codec probe.
#   A release binary (-Ddev_knobs=false) runs every cell; the few checks that
#   read dev knobs are skipped, and the summary says how many.
# Env: YAH264_CONF_JOBS      parallelism (default: cores)
#      YAH264_CONF_FAST      1 = fast mode (same as --fast)
#      YAH264_CONF_DECODERS  space-separated: ffmpeg openh264 jm (default ffmpeg)
#      YAH264_CONF_ONLY      run only the sections whose name contains this
set -euo pipefail

FIXVER=8                        # bump to invalidate cached fixtures

root="$(cd "$(dirname "$0")/.." && pwd)"
SELF="$root/scripts/conformance.sh"

# THE FIXTURE CACHE IS KEYED BY THE FFMPEG THAT BUILT IT, not by FIXVER alone.
# Every synthetic clip here is written by ffmpeg, and two ffmpegs do not write
# the same Y4M: Ubuntu 24.04's puts XCOLORRANGE=LIMITED in the header of the
# 10-bit and 4:2:2 clips where Homebrew's puts nothing, that tag reaches the
# VUI, and the bitstream moves. One worktree is read by more than one of them
# -- a container run through scripts/x86-docker.sh, then a native run -- so a
# cache keyed by version alone lets a Docker run change the result of the next
# native run in the same tree, and a round goes to a difference nobody
# introduced. It cost the x86-docker item one. The key is the binary's PATH and
# its version banner, so a Homebrew upgrade invalidates the cache too; FIXVER
# still invalidates every key at once when a fixture's RECIPE changes.
ffident="$(command -v ffmpeg 2>/dev/null || echo ffmpeg)|$(ffmpeg -version 2>/dev/null | head -1)"
ffkey="$(printf '%s' "$ffident" | cksum | awk '{printf "%08x", $1}')"
fixdir="$root/tests/.fixtures/v$FIXVER-$ffkey"

# A full gate pushes tens of gigabytes of bitstreams and recon y4m through the
# temp volume. When the volume runs out, the cells do not say "no space": they
# say "no geometry in the recon y4m header", because the recon was truncated
# to nothing. Twenty of those were read as content failures on 2026-09-19.
# Check the volume before the first encode, not after the gate is ruined.
. "$root/scripts/scratch.sh"
y264_scratch_df_guard 20 || exit 3

compute_config() {
    if [ "${YAH264_CONF_FAST:-0}" = 1 ]; then
        QPS="0 26 51"; CORPUS_FRAMES=48; DO_PROBE=0
    else
        # Bound corpus clips to 96 frames even in full mode: the corpus recon-match
        # gates content-geometry paths (crop / chroma format / 8x8), all exercised
        # within the first GOP, so the full-length clip adds runtime not coverage.
        # Untruncated 1080p clips at qp 0 (lossless) ran 12+ min each and made full
        # conformance impractical once the 720p/1080p corpus landed (2026-07 corpus
        # broadening). Override with YAH264_CONF_CORPUS_FRAMES=0 for the full clips.
        QPS="0 6 18 26 37 51"; CORPUS_FRAMES="${YAH264_CONF_CORPUS_FRAMES:-96}"; DO_PROBE=1
    fi
}

# ---------------------------------------------------------------------------
# Check functions. Each prints human-readable lines plus a final
# "SUMMARY <tests> <fails>" line the aggregator parses. All recon encodes are
# --threads 1 (see header). Output filenames are keyed per-check so parallel
# jobs never collide in the shared work dir.
# ---------------------------------------------------------------------------

md5frames() {   # md5frames <file>  -> per-frame framemd5 digests, or empty on failure
    ffmpeg -v error -i "$1" -f framemd5 - 2>/dev/null | grep -v '^#' | awk '{print $NF}'
}

rawmd5frames() {    # rawmd5frames <file.yuv> <pix_fmt> <WxH>
    # A headerless decoder dump has to be told its own geometry. framemd5 digests
    # the decoded PLANE DATA, so a raw yuv420p frame and the same frame out of a
    # y4m hash identically -- which is what makes these comparable with the
    # encoder's recon without a conversion step in between.
    ffmpeg -v error -f rawvideo -pix_fmt "$2" -s "$3" -i "$1" -f framemd5 - 2>/dev/null |
        grep -v '^#' | awk '{print $NF}'
}

y4m_geom() {    # y4m_geom <file.y4m> -> "<pix_fmt> <WxH>"
    head -c 200 "$1" 2>/dev/null | head -1 | awk '
        { w=""; h=""; pf="yuv420p"
          for (i = 1; i <= NF; i++) {
              if ($i ~ /^W[0-9]+$/) w = substr($i, 2)
              else if ($i ~ /^H[0-9]+$/) h = substr($i, 2)
              else if ($i ~ /^C422/) pf = "yuv422p"
              else if ($i ~ /^C444/) pf = "yuv444p"
              if ($i ~ /^C4[0-9][0-9]p10/) depth = "10le"
              else if ($i ~ /^C4[0-9][0-9]p12/) depth = "12le"
          }
          if (w != "" && h != "") printf "%s%s %sx%s\n", pf, depth, w, h }'
}

dec_skip() {    # dec_skip <decoder> <probe-output>  -> a reason, or empty for "go"
    # Gate on what is IN THE STREAM, never on the decoder's exit status: openh264
    # returns 0 after writing wrong pictures for B slices, so "it didn't complain"
    # is not evidence. The probe is scripts/h264_syntax.py, which reads the SPS
    # and the slice headers and decodes no slice data.
    local d="$1" p="$2" v
    cap() { printf '%s\n' "$p" | tr ' ' '\n' | sed -n "s/^$1=//p"; }
    [ "$(cap ok)" = 1 ] || { echo "stream did not parse"; return; }
    case "$d" in
        openh264)
            v="$(cap chroma)";   [ "$v" = 1 ] || { echo "openh264 decodes 4:2:0 only (chroma_format_idc $v)"; return; }
            v="$(cap bitdepth)"; [ "$v" = 8 ] || { echo "openh264 decodes 8-bit only (bit depth $v)"; return; }
            v="$(cap mbs_only)"; [ "$v" = 1 ] || { echo "openh264 refuses frame_mbs_only_flag 0"; return; }
            v="$(cap has_b)";    [ "$v" = 0 ] || { echo "openh264 mis-decodes B slices (2.6.0)"; return; }
            # measured on 2.6.0: a stream carrying scaling lists decodes with
            # wrong samples at QPs 0-3 and 40+ (main's own --cqm jvt at QP 51
            # included) while ffmpeg and the JM both match the reconstruction
            v="$(cap scaling)";  [ "$v" = 0 ] || { echo "openh264 mis-scales under a scaling matrix (2.6.0)"; return; }
            ;;
    esac
}

dec_decode() {  # dec_decode <decoder> <stream.264> <pix_fmt> <WxH> <workprefix>
    # -> per-frame digests on stdout, empty when the decoder produced nothing
    local d="$1" str="$2" pf="$3" sz="$4" p="$5"
    case "$d" in
        ffmpeg)
            md5frames "$str"
            ;;
        openh264)
            "$root/scripts/openh264-shim.sh" --decode "$str" "$p.oh.yuv" >/dev/null 2>&1 || return 0
            rawmd5frames "$p.oh.yuv" "$pf" "$sz"
            rm -f "$p.oh.yuv"
            ;;
        jm)
            # ldecod writes log.dec and dataDec.txt into the CURRENT directory
            # under fixed names, and this pool runs jobs in parallel in one work
            # dir, so each invocation gets its own.
            rm -rf "$p.jm"; mkdir -p "$p.jm"
            # DPBPLUS0=0: JM otherwise gives itself a frame more than the SPS
            # declares, which hides a DPB declared one frame short
            ( cd "$p.jm" && "$root/tools/jm/ldecod" -p InputFile="$str" \
                  -p OutputFile="$p.jm.yuv" -p DPBPLUS0=0 >/dev/null 2>&1 ) || true
            rawmd5frames "$p.jm.yuv" "$pf" "$sz"
            rm -rf "$p.jm" "$p.jm.yuv"
            ;;
    esac
}

# recon_match <label> <recon.y4m> <stream.264> <workprefix>
#   The whole multi-decoder comparison in one place: every configured decoder
#   that CAN read the stream decodes it and must reproduce the encoder's own
#   reconstruction exactly. Sets RM_T (comparisons made), RM_F (failures) and
#   appends a "DEC <name> <checked> <skipped> <fails>" tally line so the run can
#   report what each oracle really covered.
recon_match() {
    local label="$1" rec="$2" str="$3" p="$4"
    local a b d pf sz probe reason
    RM_T=0; RM_F=0
    a="$(md5frames "$rec")"
    if [ -z "$a" ]; then
        RM_T=1; RM_F=1
        echo "  FAIL $label: the encoder's own reconstruction does not decode"
        return
    fi
    read -r pf sz <<<"$(y4m_geom "$rec")"
    if [ -z "${sz:-}" ]; then
        RM_T=1; RM_F=1
        echo "  FAIL $label: no geometry in the recon y4m header"
        return
    fi
    probe=""
    for d in $DECODERS; do
        if [ "$d" != ffmpeg ]; then
            [ -z "$probe" ] && probe="$(python3 "$root/scripts/h264_syntax.py" --probe "$str" 2>/dev/null | tr '\n' ' ')"
            reason="$(dec_skip "$d" "$probe")"
            if [ -n "$reason" ]; then
                echo "DEC $d 0 1 0"
                continue
            fi
        fi
        RM_T=$((RM_T + 1))
        b="$(dec_decode "$d" "$str" "$pf" "$sz" "$p.$d")"
        if [ -n "$b" ] && [ "$a" = "$b" ]; then
            echo "DEC $d 1 0 0"
        else
            echo "  FAIL $label [$d]: reconstruction != decode"
            echo "DEC $d 1 0 1"
            RM_F=$((RM_F + 1))
        fi
    done
}

check_clip() {  # check_clip <name> <src> [extra-flags] [qp-list override]
    local name="$1" src="$2" extra="${3:-}" ok_qps=0 t=0 f=0
    local qps="${4:-$QPS}"
    local qp codec out rec
    for qp in $qps; do
        out="$work/$name.$qp.264"; rec="$work/$name.$qp.rec.y4m"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" --qp "$qp" --threads "${CLIP_THREADS:-1}" $extra \
            -o "$out" --dump-recon "$rec" 2>/dev/null || true
        if [ "$DO_PROBE" = 1 ]; then
            codec="$(ffprobe -v error -select_streams v:0 \
                     -show_entries stream=codec_name -of csv=p=0 "$out" 2>/dev/null || true)"
            if [ "$codec" != "h264" ]; then
                echo "  FAIL $name qp$qp: not recognised as H.264 (got '$codec')"
                t=$((t + 1)); f=$((f + 1)); continue
            fi
        fi
        recon_match "$name qp$qp" "$rec" "$out" "$work/$name.$qp"
        t=$((t + RM_T)); f=$((f + RM_F))
        [ "$RM_F" -eq 0 ] && [ "$RM_T" -gt 0 ] && ok_qps=$((ok_qps + 1))
    done
    [ "$ok_qps" -gt 0 ] && echo "  ok   $name (recon-match over $ok_qps QPs)"
    echo "SUMMARY $t $f"
}

# check_clip with the encoder's own threads on: a threaded encode takes a
# different partition order from --threads 1, which check_clip never reaches
check_clip_mt() {   # check_clip_mt <threads> <name> <src> [extra-flags] [qp-list override]
    local CLIP_THREADS="$1"
    shift
    check_clip "$@"
}

check_same_stream() {   # check_same_stream <label> <src> <flags> <flags-that-must-not-move-it>
    # an accepted option that has nothing to change must leave the stream alone
    local label="$1" src="$2" base="$3" extra="$4" p="$work/same_$1"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --threads 1 $base -o "$p.0.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --threads 1 $base $extra -o "$p.1.264" 2>/dev/null || true
    if [ -s "$p.0.264" ] && cmp -s "$p.0.264" "$p.1.264"; then
        echo "  ok   $extra leaves the stream unchanged ($label)"; echo "SUMMARY 1 0"
    else
        echo "  FAIL $extra changed the stream ($label)"; echo "SUMMARY 1 1"
    fi
}

check_same_stream_cut() {  # check_same_stream_cut <label> <src> <flags> <extra> <display>
    # check_same_stream, then require the cut the clip is built around: a
    # stream with no I frame there never exercised the cut, so that fails too
    check_same_stream "$1" "$2" "$3" "$4"
    local p="$work/same_$1" t
    t="$(ffprobe -v error -show_entries frame=pict_type -of csv=p=0 "$p.0.264" 2>/dev/null |
         sed -n "$(( $5 + 1 ))p" | tr -d ', ')"
    if [ "$t" = I ]; then
        echo "  ok   the cut at display $5 codes as I ($1)"; echo "SUMMARY 1 0"
    else
        echo "  FAIL no I frame at display $5, got '${t:-nothing}' ($1)"; echo "SUMMARY 1 1"
    fi
}

check_same_lead() {     # check_same_lead <label> <src> <threads> <flags> [leads, default "1 3"]
    # the lead only buffers frames past the lookahead window, so no lead may
    # move the stream. Hard at one thread; with more, identity is
    # informational (owner, 2026-09-25) and only the decode is hard.
    local label="$1" src="$2" th="$3" base="$4" leads="${5:-1 3}" p="$work/lead_$1" f=0 t=0 n last=0
    for n in 0 $leads; do
        last="$n"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $base --threads "$th" --sync-lookahead "$n" \
            -o "$p.$n.264" 2>/dev/null || true
    done
    for n in $leads; do
        if [ "$th" != 1 ]; then
            ident_info "--sync-lookahead 0 vs $n at threads $th ($label)" "$p.0.264" "$p.$n.264"
        elif [ -s "$p.0.264" ] && cmp -s "$p.0.264" "$p.$n.264"; then
            echo "  ok   --sync-lookahead $n codes what 0 codes ($label)"; t=$((t + 1))
        else
            echo "  FAIL --sync-lookahead $n changed the stream ($label)"; t=$((t + 1)); f=$((f + 1))
        fi
    done
    for n in 0 "$last"; do
        t=$((t + 1))
        if [ -z "$(md5frames "$p.$n.264")" ]; then
            echo "  FAIL does not decode ($label, --sync-lookahead $n)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $t $f"
}

check_cqm_flat() {      # check_cqm_flat <src>
    # a custom set that is 16 in every list is no matrix at all: the stream
    # must equal the one with no --cqm* option, byte for byte, whether the
    # lists came through the per-list options or through a file
    local src="$1" p="$work/cqmflat" f4 f8 t=0 f=0
    f4="$(printf '16,%.0s' $(seq 16))"; f4="${f4%,}"
    f8="$(printf '16,%.0s' $(seq 64))"; f8="${f8%,}"
    printf 'INTRA4X4_LUMA = %s\nINTER4X4_LUMA = %s\nINTRA8X8_LUMA = %s\n' \
        "$f4" "$f4" "$f8" >"$p.cfg"
    "$enc" --input-y4m "$src" --qp 26 --cabac --bframes 2 --threads 1 -o "$p.0.264" 2>/dev/null || true
    "$enc" --input-y4m "$src" --qp 26 --cabac --bframes 2 --threads 1 \
        --cqm4 "$f4" --cqm8 "$f8" -o "$p.1.264" 2>/dev/null || true
    "$enc" --input-y4m "$src" --qp 26 --cabac --bframes 2 --threads 1 \
        --cqmfile "$p.cfg" -o "$p.2.264" 2>/dev/null || true
    for k in 1 2; do
        t=$((t + 1))
        if [ -s "$p.0.264" ] && cmp -s "$p.0.264" "$p.$k.264"; then
            echo "  ok   flat matrices spelled out ($([ $k = 1 ] && echo options || echo file)) == no matrix"
        else
            echo "  FAIL flat matrices spelled out ($([ $k = 1 ] && echo options || echo file)) differ from no matrix"
            f=$((f + 1))
        fi
    done
    echo "SUMMARY $t $f"
}

check_scenecut_kf() {   # check_scenecut_kf <src>
    local src="$1" kf
    "$enc" --input-y4m "$src" --qp 26 --cabac --keyint 100 --threads 1 \
        -o "$work/sc.264" 2>/dev/null || true
    kf="$(ffprobe -v error -show_entries frame=pict_type -of csv=p=0 \
          "$work/sc.264" 2>/dev/null | grep -c I || true)"
    if [ "${kf:-0}" -ge 2 ]; then
        echo "  ok   mid-GOP cut forces a keyframe ($kf I-frames)"; echo "SUMMARY 1 0"
    else
        echo "  FAIL scene cut not detected (${kf:-0} I-frames)"; echo "SUMMARY 1 1"
    fi
}

check_flash_kf() {      # check_flash_kf <src> <expected-I-frames> <label>
    local src="$1" want="$2" label="$3" kf
    local out="$work/flash_$(basename "$src" .y4m).264"   # unique: $work is shared
    "$enc" --input-y4m "$src" --qp 26 --cabac --bframes 3 --keyint 100 --threads 1 \
        -o "$out" 2>/dev/null || true
    kf="$(ffprobe -v error -show_entries frame=pict_type -of csv=p=0 \
          "$out" 2>/dev/null | grep -c I || true)"
    if [ "${kf:-0}" -eq "$want" ]; then
        echo "  ok   $label (${kf} I-frames, want $want)"; echo "SUMMARY 1 0"
    else
        echo "  FAIL $label (${kf:-0} I-frames, want $want)"; echo "SUMMARY 1 1"
    fi
}

# ident_info <label> <a> <b>: print whether two encodes are byte-identical,
# as INFO or WARN. Never a failure (owner, 2026-09-25); the caller must not
# count it in its SUMMARY.
ident_info() {
    if [ -s "$2" ] && cmp -s "$2" "$3"; then
        echo "  INFO byte-identical: $1"
    else
        echo "  WARN not byte-identical (informational, not a failure): $1"
    fi
}

# Runs "$@", dropping its leading Y264_*=v pins on a release build, which
# would refuse them.
pinned() {
    if [ "$YAH264_CONF_DEV" != 1 ]; then
        while [ $# -gt 0 ] && [[ $1 == Y264_*=* ]]; do shift; done
    fi
    env "$@"
}

# An informational comparison whose arms pin dev knobs. A release build runs
# without the pins, so the comparison would read the designs they pin off, not races.
pinned_info() {
    if [ "$YAH264_CONF_DEV" = 1 ]; then
        ident_info "$@"
    else
        echo "  SKIP informational, the pins need a -Ddev_knobs=true build: $1"
        echo "SKIPPED 0 1"
    fi
}

check_determinism() {   # check_determinism <label> <src> [feat]
    # hard: at --threads 1 two runs must match (owner, 2026-09-25), and the
    # stream still has to decode.
    local label="$1" src="$2" feat="${3:-}"
    local p="$work/det_$label"     # unique per label: $work is shared, jobs parallel
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $feat --threads 1 -o "$p.1.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $feat --threads 1 -o "$p.2.264" 2>/dev/null || true
    if [ -z "$(md5frames "$p.1.264")" ]; then
        echo "  FAIL does not decode ($label)"; echo "SUMMARY 1 1"
    elif cmp -s "$p.1.264" "$p.2.264"; then
        echo "  ok   byte-identical across runs at threads 1 ($label)"; echo "SUMMARY 1 0"
    else
        echo "  FAIL two runs at threads 1 differ ($label)"; echo "SUMMARY 1 1"
    fi
}

check_threading() {     # check_threading <label> <src> <feat>
    # The identity comparisons here are INFORMATIONAL (owner, 2026-09-25):
    # thread-variant and run-variant output are both allowed. What stays hard
    # is that every threaded stream decodes. The pins below keep the INFO line
    # reading races rather than the designs that vary by thread count.
    # Y264_STQ=0: single-thread quality mode makes t1 output DELIBERATELY
    # differ from t2+ (owner policy, 2026-08-20). This canary exists to catch
    # RACES, so it compares with the deliberate variance pinned off; stq's own
    # identity gates live in its ship commit.
    # Y264_RCP_LAG=0: the ABR decide runs one burst ahead at threads > 1 and
    # in step single-threaded (default since 2026-09-03), so ABR output is
    # thread-variant by design; pinned off here for the same reason as the
    # carry, so the canary keeps reading races.
    # Y264_DIRECT_AUTO=0: the per-slice direct rule (the default since
    # 2026-09-03) is decided from the skippability counts folded so far, and
    # under the staircase that fold happens at burst launch, so the SAME clip
    # legitimately picks temporal on different slices at different thread
    # counts (repeat-deterministic at any fixed count: scripts/stair_determ.sh).
    # Pinned off here so the canary keeps reading races, not that design.
    # Y264_RC_CARRY=0: the ABR carry across GOP instances (2026-09-02) chains
    # each GOP to the one handed out W places earlier, W = worker count, so its
    # bits are deterministic PER thread count and differ ACROSS counts by
    # design; pinned off here for the same reason, its own gates are in its
    # ship commit (local/records/rc-carry-2026-09-02.md).
    local label="$1" src="$2" feat="$3"
    local p="$work/th_$label" lbl="${feat:-baseline}"
    # shellcheck disable=SC2086
    pinned Y264_STQ=0 Y264_RC_CARRY=0 Y264_DIRECT_AUTO=0 Y264_RCP_LAG=0 "$enc" --input-y4m "$src" --qp 26 --keyint 3 $feat --threads 1 -o "$p.1.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    pinned Y264_RC_CARRY=0 Y264_DIRECT_AUTO=0 Y264_RCP_LAG=0 "$enc" --input-y4m "$src" --qp 26 --keyint 3 $feat --threads 2 -o "$p.2.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    pinned Y264_RC_CARRY=0 Y264_DIRECT_AUTO=0 Y264_RCP_LAG=0 "$enc" --input-y4m "$src" --qp 26 --keyint 3 $feat --threads 8 -o "$p.8.264" 2>/dev/null || true
    pinned_info "threads 1 vs 2 ($lbl)" "$p.1.264" "$p.2.264"
    pinned_info "threads 1 vs 8 ($lbl)" "$p.1.264" "$p.8.264"
    # The ABR carry across per-GOP encoders (Y264_RC_CARRY, the CLI's
    # rc_state/rc_import handoff) is thread-count-VARIANT by design; two runs
    # at threads 8 with three GOPs are compared for information only.
    pinned Y264_RC_CARRY=1 "$enc" --input-y4m "$src" --bitrate 300 --keyint 4 $feat --threads 8 -o "$p.c1.264" 2>/dev/null || true
    pinned Y264_RC_CARRY=1 "$enc" --input-y4m "$src" --bitrate 300 --keyint 4 $feat --threads 8 -o "$p.c2.264" 2>/dev/null || true
    pinned_info "ABR carry across GOPs, two runs at threads 8 ($lbl)" "$p.c1.264" "$p.c2.264"
    local f=0 x
    for x in 2 8 c1; do
        if [ -z "$(md5frames "$p.$x.264")" ]; then
            echo "  FAIL threaded stream does not decode ($lbl, arm $x)"; f=$((f + 1))
        fi
    done
    [ "$f" -eq 0 ] && echo "  ok   threaded streams decode ($lbl)"
    echo "SUMMARY 3 $f"
}

check_threaded_decode() {   # check_threaded_decode <src>
    local src="$1" a
    "$enc" --input-y4m "$src" --qp 26 --keyint 3 --cabac --transform-8x8 --bframes 2 \
        --threads 8 -o "$work/thd.264" 2>/dev/null || true
    a="$(md5frames "$work/thd.264")"
    if [ -n "$a" ]; then
        echo "  ok   threaded stream decodes"; echo "SUMMARY 1 0"
    else
        echo "  FAIL threaded stream fails to decode"; echo "SUMMARY 1 1"
    fi
}

# --- item B-opengop ---------------------------------------------------------
#
# The recovery gate. A recovery_point SEI is a promise about a decode that never
# saw the stream's IDR, so the only test of it starts one: cut the elementary
# stream at the recovery point, paste the parameter sets in front, decode, and
# compare every frame from there on against the encoder's own reconstruction.
# recon_match is the wrong shape for that (it decodes the whole stream), which
# is why this cell exists beside the check_clip ones rather than instead of
# them.
check_recovery() {  # check_recovery <name> <src> <keyint> [extra-flags]
    local name="$1" src="$2" ki="$3" extra="${4:-}" t=0 f=0 out rec
    local p="$work/rec_$name"
    out="$p.264"; rec="$p.rec.y4m"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --open-gop --keyint "$ki" $extra \
        -o "$out" --dump-recon "$rec" 2>/dev/null || true
    recon_match "$name" "$rec" "$out" "$p"
    t=$((t + RM_T)); f=$((f + RM_F))
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match ($name)"
    local nth
    for nth in 1 2; do
        t=$((t + 1))
        if python3 "$root/scripts/recovery_check.py" --stream "$out" --recon "$rec" \
               --from $((ki * nth)) --nth "$nth" --quiet 2>/dev/null; then
            echo "  ok   exact from a cold start at recovery point $nth ($name)"
        else
            echo "  FAIL not exact from recovery point $nth ($name)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $t $f"
}

# A cut is a sequence boundary and stays an IDR even under --open-gop, because
# the CLI gives it its own encoder instance: that is the engine-interface
# contract a per-shot re-encode stands on. The keyframes INSIDE a shot are the
# recovery points. So this cell reads the two counts off the stream rather than
# the recon: two shots means two IDRs, and a keyint below the shot length means
# at least one recovery point.
check_ogop_cut() {  # check_ogop_cut <src> <keyint>
    local src="$1" ki="$2" t=0 f=0 out counts idr rp
    out="$work/ogop_cut.264"
    "$enc" --input-y4m "$src" --qp 26 --threads 4 --open-gop --cut-split \
        --keyint "$ki" --cabac -o "$out" 2>/dev/null || true
    counts="$(python3 "$root/scripts/recovery_check.py" --stream "$out" --count 2>/dev/null || true)"
    idr="${counts%% *}"; idr="${idr#idr=}"
    rp="${counts##* }"; rp="${rp#rp=}"
    t=$((t + 1))
    if [ "${idr:-0}" -ge 2 ]; then
        echo "  ok   --cut-split keeps the cut an IDR under --open-gop ($idr IDRs)"
    else
        echo "  FAIL --cut-split lost the cut IDR under --open-gop ($counts)"; f=$((f + 1))
    fi
    t=$((t + 1))
    if [ "${rp:-0}" -ge 1 ]; then
        echo "  ok   keyframes inside a shot are recovery points ($rp)"
    else
        echo "  FAIL no recovery point inside a shot ($counts)"; f=$((f + 1))
    fi
    t=$((t + 1))
    if [ -n "$(md5frames "$out")" ]; then
        echo "  ok   the cut-split open-GOP stream decodes"
    else
        echo "  FAIL the cut-split open-GOP stream does not decode"; f=$((f + 1))
    fi
    echo "SUMMARY $t $f"
}

# --- --intra-refresh ----------------------------------------------------------
#
# Everything an intra-refresh stream promises, read off the stream. One IDR at
# the front and none after it; one recovery_point per sweep, on the frame that
# opens it; and the promise each one makes -- recovery_frame_cnt frames on, a
# decode that started there is the encoder's own reconstruction, exactly, and
# stays so -- tested by starting one at every recovery point that has a whole
# sweep behind it. recovery_check.py reads recovery_frame_cnt out of the SEI,
# so a sweep that promised less than it delivered fails here. The sweeps start
# on the frame after the IDR and run <keyint> frames each.
check_irefresh() {  # check_irefresh <name> <src> <keyint> [extra-flags]
    local name="$1" src="$2" ki="$3" extra="${4:-}" t=0 f=0 out rec n counts idr rp want
    local p="$work/ir_$name"
    out="$p.264"; rec="$p.rec.y4m"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --intra-refresh --keyint "$ki" $extra \
        -o "$out" --dump-recon "$rec" 2>/dev/null || true
    recon_match "$name" "$rec" "$out" "$p"
    t=$((t + RM_T)); f=$((f + RM_F))
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match ($name)"
    n="$(md5frames "$rec" | wc -l | tr -d ' ')"
    counts="$(python3 "$root/scripts/recovery_check.py" --stream "$out" --count 2>/dev/null || true)"
    idr="${counts%% *}"; idr="${idr#idr=}"
    rp="${counts##* }"; rp="${rp#rp=}"
    want=$(( (n - 1 + ki - 1) / ki ))
    t=$((t + 1))
    if [ "${idr:-0}" -eq 1 ] && [ "${rp:-0}" -eq "$want" ]; then
        echo "  ok   one IDR and one recovery point per sweep ($rp over $n frames, $name)"
    else
        echo "  FAIL want idr=1 rp=$want over $n frames, got $counts ($name)"; f=$((f + 1))
    fi
    local k=1 nth=1
    while [ $((k + ki)) -le "$n" ]; do
        t=$((t + 1))
        if python3 "$root/scripts/recovery_check.py" --stream "$out" --recon "$rec" \
               --from "$k" --nth "$nth" --quiet 2>/dev/null; then
            echo "  ok   exact one sweep after a cold start at recovery point $nth ($name)"
        else
            echo "  FAIL not exact one sweep after recovery point $nth ($name)"; f=$((f + 1))
        fi
        k=$((k + ki)); nth=$((nth + 1))
    done
    echo "SUMMARY $t $f"
}

# What --intra-refresh cannot run with is refused before a byte is written,
# with B frames named on the command line first among them (a preset's own B
# frames are dropped instead, and the encode goes ahead).
check_irefresh_refusals() {  # check_irefresh_refusals <src>
    local src="$1" t=0 f=0 rc sz c out
    local cases=("--bframes 2" "--open-gop" "--cut-split" "--shot-crf --crf 26"
                 "--tff" "--stitchable")
    out="$work/ir_refuse.$$.264"
    for c in "${cases[@]}"; do
        rm -f "$out"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" --qp 26 --threads 1 --intra-refresh $c -o "$out" 2>/dev/null
        rc=$?
        sz=$([ -f "$out" ] && wc -c < "$out" || echo 0)
        t=$((t + 1))
        if [ "$rc" -ne 2 ] || [ "$sz" -ne 0 ]; then
            echo "  FAIL [--intra-refresh $c] should be refused with status 2 (status $rc, $sz bytes)"
            f=$((f + 1))
        fi
    done
    rm -f "$out"
    t=$((t + 1))
    if "$enc" --input-y4m "$src" --qp 26 --threads 1 --intra-refresh -o "$out" 2>/dev/null &&
       [ -n "$(md5frames "$out")" ]; then
        :
    else
        echo "  FAIL --intra-refresh on the default preset (B frames on) did not encode"
        f=$((f + 1))
    fi
    rm -f "$out"
    [ "$f" -eq 0 ] && echo "  ok   $((t - 1)) impossible --intra-refresh combinations refused, the preset's B frames dropped"
    echo "SUMMARY $t $f"
}

check_rc() {    # check_rc <label> <src> <spec>   -- recon-match (+ informational thread identity)
    local label="$1" src="$2" spec="$3" t=0 f=0
    local p="$work/rc_$label"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --threads 1 -o "$p.264" --dump-recon "$p.rec.y4m" 2>/dev/null || true
    recon_match "rc $label" "$p.rec.y4m" "$p.264" "$p"
    t=$((t + RM_T)); f=$((f + RM_F))
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match ($spec)"
    # A cell that DECLARES a buffer model gets the declaration read back out of
    # its own stream. Keyed on the spec rather than on the label, so the check
    # follows the flag wherever it is added and a cell cannot quietly declare an
    # HRD that nothing verifies. hrd_check exit 3 is "the stream carries no
    # HRD", which for a cell that asked for one means the flag did not take --
    # a failure, not a skip, and exactly the vacuous pass that checker exists to
    # refuse.
    case "$spec" in
      *--nal-hrd*)
        t=$((t + 1))
        if python3 "$root/scripts/hrd_check.py" "$p.264" --quiet >/dev/null 2>&1; then
            echo "  ok   HRD clean, read back out of the stream ($spec)"
        else
            echo "  FAIL hrd_check rejected the declared buffer model ($spec)"
            f=$((f + 1))
        fi
        ;;
    esac
    # --crf-max is a bound on the CODED QP, so it is read off the coded QPs and
    # not off the encoder's internals: re-encode with --frame-stats (the recon
    # dump above takes the serial path, which writes no stats) and assert the
    # ceiling. The buffer is then EXPECTED to under-run, which is the trade the
    # option makes, so vbv_check is run in the mode that reports it -- a cell
    # that simply skipped the checker would not notice the day the under-run
    # became unbounded.
    case "$spec" in
      *--crf-max*)
        local cmax cmr cmb
        cmax=$(printf '%s\n' "$spec" | sed -n 's/.*--crf-max \([0-9.]*\).*/\1/p')
        cmr=$(printf '%s\n' "$spec" | sed -n 's/.*--vbv-maxrate \([0-9]*\).*/\1/p')
        cmb=$(printf '%s\n' "$spec" | sed -n 's/.*--vbv-bufsize \([0-9]*\).*/\1/p')
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads 1 --frame-stats "$p.fs.json" -o "$p.cm.264" 2>/dev/null || true
        t=$((t + 1))
        if [ -s "$p.fs.json" ] && python3 -c "
import json,sys
qs=[json.loads(l)['qp'] for l in open('$p.fs.json') if l.strip()]
sys.exit(0 if qs and max(qs) <= $cmax else 1)
"; then
            echo "  ok   no coded QP above --crf-max $cmax ($spec)"
        else
            echo "  FAIL a coded QP went past --crf-max $cmax ($spec)"; f=$((f + 1))
        fi
        t=$((t + 1))
        if python3 "$root/scripts/vbv_check.py" "$p.cm.264" --maxrate "$cmr" --bufsize "$cmb" \
                --y4m "$src" --crf-max "$cmax" --quiet; then
            echo "  ok   vbv_check reported the --crf-max under-run ($spec)"
        else
            echo "  FAIL vbv_check refused the --crf-max stream ($spec)"; f=$((f + 1))
        fi
        ;;
    esac
    # --qpfile: every forced frame's TYPE and QP read back out of the coded
    # stats, in order. The file is the assertion, so a force that quietly did
    # not take fails here rather than passing as "the encoder chose that anyway".
    case "$spec" in
      *--qpfile*)
        local qf
        qf=$(printf '%s\n' "$spec" | sed -n 's/.*--qpfile \([^ ]*\).*/\1/p')
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads 1 --frame-stats "$p.qf.json" -o "$p.qf.264" 2>/dev/null || true
        t=$((t + 1))
        if [ -s "$p.qf.json" ] && python3 -c "
import json,sys
want={}
for line in open('$qf'):
    line=line.split('#')[0].split()
    if len(line)==3:
        want[int(line[0])]=(line[1], int(line[2]))
got={}
for l in open('$p.qf.json'):
    if l.strip():
        d=json.loads(l); got[d['frame']]=d
bad=[]
for fr,(ty,qp) in sorted(want.items()):
    d=got.get(fr)
    if d is None:
        bad.append('frame %d not coded' % fr); continue
    if ty in ('I','K') and not (d['type']=='I' and d['idr']):
        bad.append('frame %d asked IDR, coded %s idr=%d' % (fr,d['type'],d['idr']))
    if ty in ('P','p') and d['type']!='P':
        bad.append('frame %d asked P, coded %s' % (fr,d['type']))
    if ty in ('B','b') and d['type']!='B':
        bad.append('frame %d asked B, coded %s' % (fr,d['type']))
    if qp >= 0 and d['qp']!=qp:
        bad.append('frame %d asked QP %d, coded %d' % (fr,qp,d['qp']))
for b in bad: print(b, file=sys.stderr)
sys.exit(1 if bad else 0)
"; then
            echo "  ok   every forced frame honoured, type and QP ($spec)"
        else
            echo "  FAIL a forced frame was not honoured ($spec)"; f=$((f + 1))
        fi
        ;;
    esac
    # --control: every event in the log is echoed on a stats line at the frame
    # the landing rules give it (docs/live-control.md), a keyframe event codes
    # an IDR on exactly its frame, a QP_LIMITS event bounds every coded QP from
    # its frame on, and a second encode at one thread repeats the stream and
    # the stats byte for byte. The log is the assertion.
    case "$spec" in
      *--control*)
        local cf
        cf=$(printf '%s\n' "$spec" | sed -n 's/.*--control \([^ ]*\).*/\1/p')
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads 1 --frame-stats "$p.cl.json" -o "$p.cl.264" 2>/dev/null || true
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads 1 --frame-stats "$p.cl2.json" -o "$p.cl2.264" 2>/dev/null || true
        t=$((t + 1))
        if [ -s "$p.cl.json" ] && python3 -c "
import json,sys
want=[l.strip() for l in open('$cf') if l.strip() and not l.lstrip().startswith('#')]
rows={}
echo=[]
for l in open('$p.cl.json'):
    if l.strip():
        d=json.loads(l); rows[d['frame']]=d
        for c in d.get('control',[]): echo.append((c,d['frame']))
bad=[]
got=[c for c,_ in echo]
for w in want:
    if w not in got: bad.append('not echoed: '+w)
for c,at in echo:
    f=int(c.split()[0]); kind=c.split()[1]
    if kind in ('key','qp','zone') and at!=f: bad.append('%s landed at %d' % (c,at))
    if kind in ('rate','crf') and at<f: bad.append('%s landed early, at %d' % (c,at))
    if kind=='key' and not rows[f]['idr']: bad.append('frame %d asked IDR, coded %s' % (f,rows[f]['type']))
    if kind=='qp':
        a=dict(x.split('=') for x in c.split()[2:])
        lo=int(a.get('min',0)); hi=int(a.get('max',51))
        for fr,d in rows.items():
            if fr>=f and not lo<=d['qp']<=hi: bad.append('frame %d qp %d outside %s' % (fr,d['qp'],c))
for b in bad[:8]: print(b, file=sys.stderr)
sys.exit(1 if bad else 0)
"; then
            echo "  ok   every control event landed where the rules put it ($spec)"
        else
            echo "  FAIL a control event did not land where the rules put it ($spec)"; f=$((f + 1))
        fi
        t=$((t + 1))
        if [ -s "$p.cl.264" ] && cmp -s "$p.cl.264" "$p.cl2.264" && cmp -s "$p.cl.json" "$p.cl2.json"; then
            echo "  ok   repeats byte for byte at one thread ($spec)"
        else
            echo "  FAIL a second encode at one thread differed ($spec)"; f=$((f + 1))
        fi
        rm -f "$p.cl.264" "$p.cl2.264" "$p.cl.json" "$p.cl2.json"
        ;;
    esac
    # --zones q=N: a fixed QP is the base the cascade sits on, so every P frame
    # inside the zone codes exactly N whatever the rate control would have
    # picked. Read back out of the coded stats, so a zone that parsed but did
    # not reach the frame fails here.
    case "$spec" in
      *--zones*q=*)
        local zs
        zs=$(printf '%s\n' "$spec" | sed -n 's/.*--zones \([^ ]*\).*/\1/p')
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads 1 --frame-stats "$p.zq.json" -o "$p.zq.264" 2>/dev/null || true
        t=$((t + 1))
        if [ -s "$p.zq.json" ] && python3 -c "
import json,sys
zones=[]
for z in '$zs'.split('/'):
    a,b,o=z.split(',')
    if o.startswith('q='): zones.append((int(a),int(b),int(o[2:])))
bad=[]; seen=0
for l in open('$p.zq.json'):
    if not l.strip(): continue
    d=json.loads(l)
    for a,b,q in zones:
        if a<=d['frame']<=b and d['type']=='P':
            seen+=1
            if d['qp']!=q: bad.append('frame %d in q=%d zone coded %d' % (d['frame'],q,d['qp']))
for b in bad: print(b, file=sys.stderr)
sys.exit(1 if bad or not seen else 0)
"; then
            echo "  ok   every P frame in a q= zone coded at the zone's QP ($spec)"
        else
            echo "  FAIL a q= zone did not set its P frames' QP ($spec)"; f=$((f + 1))
        fi
        ;;
    esac
    # threads 1 vs 4: informational since 2026-09-25 (thread-variant output
    # is allowed); the threads-4 stream still has to decode.
    t=$((t + 1))
    # shellcheck disable=SC2086
    pinned Y264_STQ=0 Y264_RC_CARRY=0 Y264_DIRECT_AUTO=0 Y264_RCP_LAG=0 "$enc" --input-y4m "$src" $spec --keyint 6 --threads 1 -o "$p.1.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    pinned Y264_RC_CARRY=0 Y264_DIRECT_AUTO=0 Y264_RCP_LAG=0 "$enc" --input-y4m "$src" $spec --keyint 6 --threads 4 -o "$p.4.264" 2>/dev/null || true
    pinned_info "threads 1 vs 4 ($spec)" "$p.1.264" "$p.4.264"
    if [ -n "$(md5frames "$p.4.264")" ]; then
        echo "  ok   threads-4 stream decodes ($spec)"
    else
        echo "  FAIL threads-4 stream does not decode ($spec)"; f=$((f + 1))
    fi
    echo "SUMMARY $t $f"
}

check_ratetol() {   # check_ratetol <label> <src> <bitrate> <frames> <order>  -- the tolerance ORDERS
    # --ratetol is a tolerance, so what it promises is an ORDER and not a
    # number: a tighter tolerance tracks the target more closely than the
    # default, and none at all tracks it no better. The cell asserts that on
    # the coded size, which is the only thing a caller can see, and it asserts
    # the default arm byte-for-byte against no flag at all -- the identity
    # claim the whole option rests on. <order> 1 also asserts default against
    # inf, which only a real clip separates beyond noise.
    local label="$1" src="$2" rate="$3" nf="$4" order="$5" t=0 f=0
    local p="$work/rt_$label" fl="--frames $4 --bitrate $3 --threads 1"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $fl -o "$p.def.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $fl --ratetol 1.0 -o "$p.one.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $fl --ratetol 0.1 -o "$p.tight.264" 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $fl --ratetol inf -o "$p.inf.264" 2>/dev/null || true
    t=$((t + 1))
    if [ -s "$p.def.264" ] && cmp -s "$p.def.264" "$p.one.264"; then
        echo "  ok   --ratetol 1.0 is byte-identical to no --ratetol"
    else
        echo "  FAIL --ratetol at its default moved the stream"; f=$((f + 1))
    fi
    t=$((t + 1))
    if [ -s "$p.tight.264" ] && ! cmp -s "$p.def.264" "$p.tight.264"; then
        echo "  ok   --ratetol 0.1 changes the stream"
    else
        echo "  FAIL --ratetol 0.1 left the stream as it was"; f=$((f + 1))
    fi
    t=$((t + 1))
    if python3 -c "
import os,sys
fps = 30.0
hdr = open('$src', 'rb').readline().split()
for tok in hdr:
    if tok.startswith(b'F'):
        n, d = tok[1:].split(b':'); fps = int(n) / int(d)
tgt = $rate * 1000.0 / fps * $nf / 8.0     # bytes the target asks for over the clip
d = {k: abs(os.path.getsize('$p.%s.264' % k) - tgt) for k in ('def','tight','inf')}
print('  ratetol deviation from target, bytes: default %.0f, tight %.0f, inf %.0f' %
      (d['def'], d['tight'], d['inf']))
ok = d['tight'] < d['def'] and d['tight'] <= d['inf']
if $order:
    ok = ok and d['def'] <= d['inf']
sys.exit(0 if ok else 1)
"; then
        echo "  ok   the arms order: tight closest$( [ "$order" = 1 ] && echo ', inf furthest')"
    else
        echo "  FAIL the --ratetol arms did not order"; f=$((f + 1))
    fi
    echo "SUMMARY $t $f"
}

check_fnwrap() {   # check_fnwrap <src>  -- frame_num wrap under a B-pyramid (review 2026-09-04)
    # MaxFrameNum is 256 with a pyramid; two references per 4-frame mini-GOP
    # wrap it after ~512 display frames. The DPB's sliding window must evict
    # by FrameNumWrap or the first reference after the wrap is thrown out and
    # the decoder's DPB diverges (missing references, then a slot -1 index).
    local src="$1" p="$work/fnwrap"
    "$enc" --input-y4m "$src" --keyint 2000 --no-scenecut --bframes 3 --ref 1 --qp 30 \
        --threads 1 -o "$p.264" --dump-recon "$p.rec.y4m" 2>/dev/null || true
    recon_match "frame_num wrap" "$p.rec.y4m" "$p.264" "$p"
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match across the frame_num wrap (560 frames, b-pyramid)"
    echo "SUMMARY $RM_T $RM_F"
}

# The field twin. frame_num advances once per PAIR, so the wrap comes at the
# same 560 frames -- but a field list is addressed in picNum, which is
# 2*FrameNumWrap + 1, and the reordering this encoder writes walks it by
# subtracting 2 from a running predecessor. Both of those are modulo
# MaxPicNum at the decoder, and this is the cell that says so.
check_fnwrap_paff() {   # check_fnwrap_paff <src>
    local src="$1" p="$work/fnwrap_paff"
    "$enc" --input-y4m "$src" --keyint 2000 --no-scenecut --tff --cabac --ref 3 --qp 30 \
        --threads 1 -o "$p.264" --dump-recon "$p.rec.y4m" 2>/dev/null || true
    recon_match "frame_num wrap (fields)" "$p.rec.y4m" "$p.264" "$p"
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match across the frame_num wrap (560 frames, field pairs)"
    echo "SUMMARY $RM_T $RM_F"
}

# Picture positions past 16 bits: 17,500 frames with no IDR after the first.
check_longgop() {   # check_longgop <name> <src> <opts>
    local name="$1" src="$2" opts="$3" p="$work/$1"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --no-scenecut --crf 38 --threads 1 $opts \
        -o "$p.264" --dump-recon "$p.rec.y4m" 2>/dev/null || true
    recon_match "$name" "$p.rec.y4m" "$p.264" "$p"
    [ "$RM_F" -eq 0 ] && echo "  ok   recon-match over 17,500 frames after one IDR ($opts)"
    echo "SUMMARY $RM_T $RM_F"
}

# --pass 3 reads the stats AND writes them back, so the gate is two things at
# once: the pass-3 stream must recon-match, and the file it leaves behind must
# still feed a pass 2. Both halves run serially, because --dump-recon does.
# --profile is a constraint, so half its contract is what it REFUSES. A
# refusal that exits 0 and writes an empty file is the failure mode this
# checks for: status must be the refusal's own (a crash is not a refusal) AND
# no stream may appear.
check_profile_refusals() {  # check_profile_refusals <src>
    local src="$1" t=0 f=0 rc sz
    local cases=(
        "2|--profile baseline --cabac"
        "2|--profile baseline --bframes 3"
        "2|--profile baseline --transform-8x8"
        "2|--profile main --transform-8x8"
        "2|--profile main --cqm jvt"
        "1|--profile high10"
        "2|--profile nosuchprofile"
    )
    local c want args out
    for c in "${cases[@]}"; do
        want="${c%%|*}"; args="${c#*|}"
        out="$work/prof_refuse.$$.264"
        rm -f "$out"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" --qp 26 --threads 1 $args -o "$out" 2>/dev/null
        rc=$?
        sz=$([ -f "$out" ] && wc -c < "$out" || echo 0)
        t=$((t + 1))
        if [ "$rc" -ne "$want" ] || [ "$sz" -ne 0 ]; then
            echo "  FAIL [$args] should be refused with status $want (status $rc, $sz bytes)"
            f=$((f + 1))
        fi
        rm -f "$out"
    done
    [ "$f" -eq 0 ] && echo "  ok   $t impossible --profile combinations refused, no stream written"
    echo "SUMMARY $t $f"
}

# The level the SPS declares, read back by an independently transcribed
# Table A-1 (scripts/level_check.py), with --strict-mv so the VUI's own
# vertical MV bound has to fit the level too. --exact additionally demands the
# declared level equals the lowest conformant one, i.e. the encoder's auto pick
# is not merely legal but minimal.
# --weightp: the three modes, the two refusals, and the two properties that are
# not visible in a recon-match. The recon-match cells below cover the streams;
# this covers what the flag is FOR.
check_weightp() {   # check_weightp <fade src> <xfade src>
    local src="$1" xsrc="$2" t=0 f=0 rc sz d
    local out="$work/wp.$$.264" out2="$work/wp2.$$.264"
    # Refusals: a mode that cannot do what it says is refused, never left inert.
    local c args
    for args in "--weightp 2 --ref 1" "--weightp 2 --tff" "--weightp 3"; do
        rm -f "$out"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" --qp 26 --threads 1 $args -o "$out" 2>/dev/null
        rc=$?
        sz=$([ -f "$out" ] && wc -c < "$out" || echo 0)
        t=$((t + 1))
        if [ "$rc" -eq 0 ] || [ "$sz" -ne 0 ]; then
            echo "  FAIL [$args] should be refused (status $rc, $sz bytes)"
            f=$((f + 1))
        fi
    done
    # --weightp 1 is the level every encode ran at before the flag existed.
    rm -f "$out" "$out2"
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --ref 3 -o "$out" 2>/dev/null
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --ref 3 --weightp 1 -o "$out2" 2>/dev/null
    t=$((t + 1))
    if ! cmp -s "$out" "$out2"; then
        echo "  FAIL --weightp 1 is not byte-identical to the default"
        f=$((f + 1))
    fi
    # --weightp 0 takes the tool out of the stream, and with it the one reason
    # the derivation could never claim Baseline.
    rm -f "$out"
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cavlc --bframes 0 \
        --no-transform-8x8 --weightp 0 -o "$out" 2>/dev/null
    t=$((t + 1))
    if [ "$(python3 - "$out" <<'PY'
import sys, os
sys.path.insert(0, os.path.join(os.environ["YAH264_ROOT"], "scripts"))
import h264_syntax as hs
print(hs.probe(sys.argv[1])["profile"])
PY
)" != "66" ]; then
        echo "  FAIL --weightp 0 with CAVLC and no B frames should declare Baseline"
        f=$((f + 1))
    fi
    # And the cells below only test --weightp 2 if --weightp 2 does something:
    # the duplicate slot has to fire on the clip the gate points it at.
    # The slot count comes from a stat knob, which a release build doesn't read.
    if [ "$YAH264_CONF_DEV" = 1 ]; then
        d="$(Y264_WEIGHTP_STAT=1 "$enc" --input-y4m "$xsrc" --qp 26 --threads 1 \
             --cabac --ref 3 --weightp 2 -o "$out" 2>&1 \
             | sed 's/[^0-9 ]/ /g' | awk '{d += $3} END {print d + 0}')"
        t=$((t + 1))
        if [ "${d:-0}" -lt 1 ]; then
            echo "  FAIL --weightp 2 spent no duplicate slot on the crossfade clip"
            f=$((f + 1))
        fi
        d="$d duplicate slots at 2"
    else
        echo "  SKIP --weightp 2 duplicate-slot count: it needs a -Ddev_knobs=true build"
        echo "SKIPPED 1 0"
        d="duplicate slots not counted"
    fi
    [ "$f" -eq 0 ] && echo "  ok   --weightp: 3 refusals, 1 byte-identical, Baseline at 0, $d"
    echo "SUMMARY $t $f"
}

check_level() {     # check_level <name> <src> [flags] [level_check extra]
    local name="$1" src="$2" flags="${3:-}" extra="${4:-}" t=0 f=0
    local out="$work/lvl_$name.264"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --qp 26 --threads 1 $flags -o "$out" 2>/dev/null || true
    t=1
    # shellcheck disable=SC2086
    if python3 "$root/scripts/level_check.py" "$out" --y4m "$src" --strict-mv --quiet $extra; then
        echo "  ok   $name level + vertical MV bound conformant"
    else
        echo "  FAIL $name level check"; f=1
    fi
    echo "SUMMARY $t $f"
}

# --stitchable claims the SPS stops depending on --ref and --bframes. That is a
# claim about two encodes at once, so the check IS two encodes: different ref
# and bframe counts at the same geometry must produce the same SPS NAL, and
# without the flag they must not (or the flag is measuring nothing).
check_stitch_sps() {    # check_stitch_sps <src>
    local src="$1" t=0 f=0 a b c d
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --bframes 3 --ref 4 --stitchable \
        -o "$work/st_a.264" 2>/dev/null || true
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --bframes 0 --ref 1 --stitchable \
        -o "$work/st_b.264" 2>/dev/null || true
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --bframes 3 --ref 4 \
        -o "$work/st_c.264" 2>/dev/null || true
    "$enc" --input-y4m "$src" --qp 26 --threads 1 --cabac --bframes 0 --ref 1 \
        -o "$work/st_d.264" 2>/dev/null || true
    a="$(first_nal_md5 "$work/st_a.264")"; b="$(first_nal_md5 "$work/st_b.264")"
    c="$(first_nal_md5 "$work/st_c.264")"; d="$(first_nal_md5 "$work/st_d.264")"
    t=$((t + 1))
    if [ -n "$a" ] && [ "$a" = "$b" ]; then
        echo "  ok   --stitchable: the SPS is the same at ref4/b3 and ref1/b0"
    else
        echo "  FAIL --stitchable: SPS still moves with --ref/--bframes"; f=$((f + 1))
    fi
    t=$((t + 1))
    if [ -n "$c" ] && [ "$c" != "$d" ]; then
        echo "  ok   without it the SPS does move, so the check is measuring something"
    else
        echo "  FAIL the control arm: SPS identical without --stitchable too"; f=$((f + 1))
    fi
    echo "SUMMARY $t $f"
}

first_nal_md5() {   # first_nal_md5 <annexb file> -> md5 of the first NAL
    python3 - "$1" <<'PY'
import sys, hashlib
d = open(sys.argv[1], "rb").read()
i = d.find(b"\x00\x00\x00\x01")
j = d.find(b"\x00\x00\x00\x01", i + 4)
print(hashlib.md5(d[i:j if j > 0 else len(d)]).hexdigest() if i >= 0 else "")
PY
}

# --input-raw with the right geometry must reproduce the Y4M encode exactly.
# The oracle is the same clip with its header stripped, so any disagreement is
# the reader and not the encoder. The geometry, frame rate and sample aspect
# come out of the Y4M header the raw file no longer has.
check_raw_equiv() {     # check_raw_equiv <y4m src>
    local src="$1" t=0 f=0 th
    # Keyed on the source: this runs once per fixture and the pool runs the
    # calls CONCURRENTLY in one shared work dir. A fixed name here had the two
    # depth arms overwriting each other's input and reading as a failure.
    local key; key="$(basename "$src" .y4m)"
    local raw="$work/raw_in.$key.yuv"
    local hdr wh fps sar sarflag rng rngflag
    hdr="$(head -c 200 "$src" | head -1)"
    wh="$(printf '%s' "$hdr" | awk '{for(i=1;i<=NF;i++){if($i~/^W/)w=substr($i,2);if($i~/^H/)h=substr($i,2)}print w "x" h}')"
    fps="$(printf '%s' "$hdr" | awk '{for(i=1;i<=NF;i++)if($i~/^F/){s=substr($i,2);gsub(":","/",s);print s}}')"
    sar="$(printf '%s' "$hdr" | awk '{for(i=1;i<=NF;i++)if($i~/^A/)print substr($i,2)}')"
    [ -z "$fps" ] && fps="25/1"
    sarflag=""
    [ -n "$sar" ] && [ "$sar" != "0:0" ] && sarflag="--sar $sar"
    # The colour range has to be carried across exactly as the SAR is, and for
    # the same reason: the Y4M path reads XCOLORRANGE off the header and
    # signals it in the VUI, raw input has no header to read it from, so
    # without this the two arms differ by the one byte that flag costs and the
    # check reports a defect that is not there.
    #
    # It went unnoticed because it depends on WHICH ffmpeg built the fixtures.
    # The Homebrew build writes no XCOLORRANGE tag, so on the owner's box the
    # two arms agreed by accident; Ubuntu's writes XCOLORRANGE=LIMITED on the
    # 10-bit and 4:2:2 clips, so the first Linux run of this suite failed
    # syn_p10_420 and syn_p10_422 at both thread counts and nothing else.
    rng="$(printf '%s' "$hdr" | awk '{for(i=1;i<=NF;i++)if($i~/^XCOLORRANGE=/)print tolower(substr($i,13))}')"
    rngflag=""
    case "$rng" in
        limited|mpeg|tv) rngflag="--range limited" ;;
        full|jpeg|pc)    rngflag="--range full" ;;
    esac
    local pf csp
    pf="$(y4m_geom "$src" | awk '{print $1}')"
    [ -z "$pf" ] && pf=yuv420p
    # the flag spells the format the way the Y4M C tag does: 420/422/444 with
    # an optional p10, which is also the one field raw input cannot carry.
    csp="$(printf '%s' "$pf" | sed -e 's/^yuv//' -e 's/le$//')"
    ffmpeg -v error -i "$src" -f rawvideo -pix_fmt "$pf" "$raw" -y 2>/dev/null
    # hard at threads 1; at threads 4 identity is informational (2026-09-25).
    for th in 1 4; do
        [ "$th" -eq 1 ] && t=$((t + 1))
        "$enc" --input-y4m "$src" --qp 26 --cabac --threads "$th" \
            -o "$work/raw_a.$key.$th.264" 2>/dev/null || true
        # shellcheck disable=SC2086
        "$enc" --input-raw "$raw" --input-res "$wh" --input-csp "$csp" --fps "$fps" $sarflag $rngflag \
            --qp 26 --cabac --threads "$th" -o "$work/raw_b.$key.$th.264" 2>/dev/null || true
        if [ "$th" -ne 1 ]; then
            ident_info "--input-raw vs Y4M at t$th" "$work/raw_a.$key.$th.264" "$work/raw_b.$key.$th.264"
        elif [ -s "$work/raw_a.$key.$th.264" ] && cmp -s "$work/raw_a.$key.$th.264" "$work/raw_b.$key.$th.264"; then
            echo "  ok   --input-raw == the same clip as Y4M, byte for byte (t$th)"
        else
            echo "  FAIL --input-raw differs from the Y4M encode (t$th)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $t $f"
}

# --seek N must equal encoding a clip whose first N frames were already gone.
check_seek_equiv() {    # check_seek_equiv <src>
    local src="$1" t=1 f=0 pf key
    key="$(basename "$src" .y4m)"
    # The reference has to come back at the SOURCE's depth, or the two arms
    # would be comparing an 8-bit encode against a 10-bit one.
    pf="$(y4m_geom "$src" | awk '{print $1}')"; [ -z "$pf" ] && pf=yuv420p
    ffmpeg -v error -i "$src" -vf trim=start_frame=7 -frames:v 24 \
        -pix_fmt "$pf" -strict -1 -f yuv4mpegpipe "$work/seek_ref.$key.y4m" -y 2>/dev/null
    "$enc" --input-y4m "$src" --seek 7 --frames 24 --qp 26 --cabac --threads 1 \
        -o "$work/seek_a.$key.264" 2>/dev/null || true
    "$enc" --input-y4m "$work/seek_ref.$key.y4m" --frames 24 --qp 26 --cabac --threads 1 \
        -o "$work/seek_b.$key.264" 2>/dev/null || true
    if cmp -s "$work/seek_a.$key.264" "$work/seek_b.$key.264"; then
        echo "  ok   --seek 7 == a clip trimmed to frame 7, byte for byte"
    else
        echo "  FAIL --seek 7 differs from the pre-trimmed clip"; f=1
    fi
    echo "SUMMARY $t $f"
}

# --crop-rect must equal encoding a clip that was already cropped.
check_crop_equiv() {    # check_crop_equiv <src>
    local src="$1" t=0 f=0 th pf wh cw ch key
    key="$(basename "$src" .y4m)"
    pf="$(y4m_geom "$src" | awk '{print $1}')"; [ -z "$pf" ] && pf=yuv420p
    wh="$(y4m_geom "$src" | awk '{print $2}')"
    cw=$(( ${wh%x*} - 32 )); ch=$(( ${wh#*x} - 32 ))
    ffmpeg -v error -i "$src" -vf "crop=$cw:$ch:16:16" -frames:v 8 \
        -pix_fmt "$pf" -strict -1 -f yuv4mpegpipe "$work/crop_ref.$key.y4m" -y 2>/dev/null
    # hard at threads 1; at threads 4 identity is informational (2026-09-25).
    for th in 1 4; do
        [ "$th" -eq 1 ] && t=$((t + 1))
        # --frames on BOTH arms: the reference is trimmed to 8 and a fixture
        # longer than that would otherwise put 12 frames against 8.
        "$enc" --input-y4m "$src" --crop-rect 16,16,16,16 --frames 8 --qp 26 --cabac --threads "$th" \
            -o "$work/crop_a.$key.$th.264" 2>/dev/null || true
        "$enc" --input-y4m "$work/crop_ref.$key.y4m" --frames 8 --qp 26 --cabac --threads "$th" \
            -o "$work/crop_b.$key.$th.264" 2>/dev/null || true
        if [ "$th" -ne 1 ]; then
            ident_info "--crop-rect vs pre-cropped at t$th" "$work/crop_a.$key.$th.264" "$work/crop_b.$key.$th.264"
        elif [ -s "$work/crop_a.$key.$th.264" ] && cmp -s "$work/crop_a.$key.$th.264" "$work/crop_b.$key.$th.264"; then
            echo "  ok   --crop-rect == a pre-cropped clip, byte for byte (t$th)"
        else
            echo "  FAIL --crop-rect differs from the pre-cropped clip (t$th)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $t $f"
}

check_pass3() {     # check_pass3 <src>
    local src="$1" a b t=0 f=0
    local st="$work/p3.stats"
    "$enc" --input-y4m "$src" --cabac --bframes 3 --pass 1 \
        --stats "$st" --threads 1 -o /dev/null 2>/dev/null || true
    "$enc" --input-y4m "$src" --cabac --bframes 3 --pass 3 \
        --stats "$st" --bitrate 600 --threads 1 \
        -o "$work/p3.264" --dump-recon "$work/p3.rec.y4m" 2>/dev/null || true
    t=$((t + 1))
    a="$(md5frames "$work/p3.rec.y4m")"; b="$(md5frames "$work/p3.264")"
    if [ -n "$a" ] && [ "$a" = "$b" ]; then
        echo "  ok   pass3 recon-match"
    else
        echo "  FAIL pass3 recon mismatch"; f=$((f + 1))
    fi
    "$enc" --input-y4m "$src" --cabac --bframes 3 --pass 2 \
        --stats "$st" --bitrate 600 --threads 1 \
        -o "$work/p3b.264" --dump-recon "$work/p3b.rec.y4m" 2>/dev/null || true
    t=$((t + 1))
    a="$(md5frames "$work/p3b.rec.y4m")"; b="$(md5frames "$work/p3b.264")"
    if [ -n "$a" ] && [ "$a" = "$b" ]; then
        echo "  ok   pass2 over the stats pass3 rewrote"
    else
        echo "  FAIL pass2 cannot use the stats pass3 wrote"; f=$((f + 1))
    fi
    echo "SUMMARY $t $f"
}

check_twopass() {   # check_twopass <name> <src> [pass-2 args]
    local name="$1" src="$2" args="${3:-}"
    "$enc" --input-y4m "$src" --cabac --bframes 3 --pass 1 \
        --stats "$work/2p.$name.stats" --threads 1 -o /dev/null 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" --cabac --bframes 3 --pass 2 \
        --stats "$work/2p.$name.stats" --bitrate 600 --threads 1 $args \
        -o "$work/2p.$name.264" --dump-recon "$work/2p.$name.rec.y4m" 2>/dev/null || true
    recon_match "2-pass $name" "$work/2p.$name.rec.y4m" "$work/2p.$name.264" "$work/2p.$name"
    [ "$RM_F" -eq 0 ] && echo "  ok   $name recon-match (pass 2)"
    echo "SUMMARY $RM_T $RM_F"
}

# --nal-hrd two-pass over scene cuts, at one thread and at four: both passes,
# then the buffer model read back out of the stream. Four threads is where a
# rule once put the encode back on the per-GOP path, which leaves a scene-cut
# IDR without its buffering period. A stream with only one IDR would pass
# vacuously, so the cell asks for more than one.
check_hrd_mt() {   # check_hrd_mt <name> <src> <spec>
    local name="$1" src="$2" spec="$3" t f=0 n=0 p idrs
    for t in 1 4; do
        p="$work/hrdmt.$name.t$t"
        n=$((n + 1))
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads $t --pass 1 --stats "$p.stats" -o /dev/null 2>/dev/null || true
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads $t --pass 2 --stats "$p.stats" -o "$p.264" 2>/dev/null || true
        idrs=$(python3 -c "
import sys; sys.path.insert(0, '$root/scripts'); import h264_syntax as H
print(sum(n['type'] == 5 for n in H.split_nals(H.read_stream('$p.264'))))" 2>/dev/null || echo 0)
        if [ "${idrs:-0}" -gt 1 ] && python3 "$root/scripts/hrd_check.py" "$p.264" --quiet >/dev/null 2>&1; then
            echo "  ok   HRD clean over $idrs IDRs, two-pass at $t thread(s) ($spec)"
        else
            echo "  FAIL hrd_check over $idrs IDRs, two-pass at $t thread(s) ($spec)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $n $f"
}

# one-pass --nal-hrd at one thread and at three. --nal-hrd runs one encoder,
# so the threads go to the lookahead and the row wavefront, and every burst
# must still take the serial re-encode that holds it to the declared buffer.
# The clip has to cut to an IDR mid-stream: the buffer is tightest after one.
check_hrd_1pass() {   # check_hrd_1pass <name> <src> <spec>
    local name="$1" src="$2" spec="$3" t f=0 n=0 p idrs
    for t in 1 3; do
        p="$work/hrd1p.$name.t$t"
        n=$((n + 1))
        rm -f "$p.264"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads $t -o "$p.264" 2>/dev/null || true
        idrs=$(python3 -c "
import sys; sys.path.insert(0, '$root/scripts'); import h264_syntax as H
print(sum(n['type'] == 5 for n in H.split_nals(H.read_stream('$p.264'))))" 2>/dev/null || echo 0)
        if [ "${idrs:-0}" -gt 1 ] && python3 "$root/scripts/hrd_check.py" "$p.264" --quiet >/dev/null 2>&1; then
            echo "  ok   HRD clean over $idrs IDRs at $t thread(s) ($spec)"
        else
            echo "  FAIL hrd_check over $idrs IDRs at $t thread(s) ($spec)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $n $f"
}

# vbv_check at one thread and at three: a pooled burst is coded on its
# predictions, so a short buffer underflows threaded where one thread can't
check_vbv_mt() {   # check_vbv_mt <name> <src> <spec>
    local name="$1" src="$2" spec="$3" t f=0 n=0 p mr bs
    mr=$(printf '%s\n' "$spec" | sed -n 's/.*--vbv-maxrate \([0-9]*\).*/\1/p')
    bs=$(printf '%s\n' "$spec" | sed -n 's/.*--vbv-bufsize \([0-9]*\).*/\1/p')
    for t in 1 3; do
        p="$work/vbvmt.$name.t$t"
        n=$((n + 1))
        rm -f "$p.264"
        # shellcheck disable=SC2086
        "$enc" --input-y4m "$src" $spec --threads $t -o "$p.264" 2>/dev/null || true
        if [ -s "$p.264" ] && python3 "$root/scripts/vbv_check.py" "$p.264" --maxrate "$mr" \
                --bufsize "$bs" --y4m "$src" --quiet >/dev/null 2>&1; then
            echo "  ok   no VBV underflow at $t thread(s) ($spec)"
        else
            echo "  FAIL VBV underflow at $t thread(s) ($spec)"; f=$((f + 1))
        fi
    done
    echo "SUMMARY $n $f"
}

# --intra-refresh two-pass at four threads: one IDR in the whole stream. The
# two-pass path choice used to put it back on the per-GOP path, where every
# GOP opens with its own IDR.
check_ir_mt() {   # check_ir_mt <name> <src> <spec>
    local name="$1" src="$2" spec="$3" p="$work/irmt.$1" f=0 idrs
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --threads 4 --pass 1 --stats "$p.stats" -o /dev/null 2>/dev/null || true
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --threads 4 --pass 2 --stats "$p.stats" -o "$p.264" 2>/dev/null || true
    idrs=$(python3 -c "
import sys; sys.path.insert(0, '$root/scripts'); import h264_syntax as H
print(sum(n['type'] == 5 for n in H.split_nals(H.read_stream('$p.264'))))" 2>/dev/null || echo 0)
    if [ "$idrs" = 1 ] && ffmpeg -v error -xerror -i "$p.264" -f null - 2>/dev/null; then
        echo "  ok   one IDR, two-pass at 4 threads ($spec)"
    else
        echo "  FAIL $idrs IDRs or a failed decode, two-pass at 4 threads ($spec)"; f=1
    fi
    echo "SUMMARY 1 $f"
}

# recon match under rate control at two threads, where sibling B leaves are
# coded side by side; check_clip and check_rc match one-thread streams only
check_rc_mt() {   # check_rc_mt <name> <src> <spec>
    local name="$1" src="$2" spec="$3" p="$work/rcmt.$1"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --threads 2 -o "$p.264" --dump-recon "$p.rec.y4m" 2>/dev/null || true
    recon_match "rc_mt $name" "$p.rec.y4m" "$p.264" "$p"
    [ "$RM_F" -eq 0 ] && [ "$RM_T" -gt 0 ] && echo "  ok   recon-match at 2 threads ($spec)"
    echo "SUMMARY $RM_T $RM_F"
}

# A --qpfile force the encoder refuses only once the frames behind it are
# coded surfaces in a GOP worker's flush. That GOP's output stops there, so
# the run must either fail or deliver every frame: an exit 0 with a short
# stream is the failure this cell is for.
check_qpfile_mt() {   # check_qpfile_mt <name> <src> <frames> <qpfile lines> <spec>
    local name="$1" src="$2" n="$3" lines="$4" spec="$5" p="$work/qpmt.$1" rc got f=0
    printf '%b' "$lines" > "$p.qp"
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --frames "$n" --qpfile "$p.qp" --threads 4 -o "$p.264" 2>/dev/null
    rc=$?
    got=$(ffprobe -v error -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$p.264" 2>/dev/null)
    if [ "$rc" -ne 0 ] || [ "${got:-0}" = "$n" ]; then
        echo "  ok   exit $rc with $got of $n frames ($spec)"
    else
        echo "  FAIL exit 0 with $got of $n frames ($spec)"; f=1
    fi
    echo "SUMMARY 1 $f"
}

# One-frame GOPs on parallel workers: every GOP opens with an IDR, so two IDRs
# meet at every join, and 7.4.3 wants their idr_pic_id to differ. The stream
# is read for the ids, and each configured decoder must give one digest per
# frame, all of them alike (the JM stops at the first repeated id).
check_idr_ids_mt() {   # check_idr_ids_mt <name> <src> <frames> <spec>
    local name="$1" src="$2" n="$3" spec="$4" p="$work/idrmt.$1" f=0 t=0 ref="" d got wh
    # shellcheck disable=SC2086
    "$enc" --input-y4m "$src" $spec --keyint 1 --frames "$n" --threads 3 -o "$p.264" 2>/dev/null || true
    t=$((t + 1))
    if python3 -c "
import sys; sys.path.insert(0, '$root/scripts'); import h264_syntax as H
aus, _ = H.split_aus(H.read_stream('$p.264'))
ids = []
for a in aus:
    s = [x for x in a['nals'] if x['type'] == 5][0]
    b = H.Bits(s['rbsp']); b.ue(); b.ue(); b.ue(); b.u(a['sps']['log2_max_frame_num'])
    ids.append(b.ue())
sys.exit(0 if len(ids) == $n and all(x != y for x, y in zip(ids, ids[1:])) else 1)" 2>/dev/null; then
        echo "  ok   consecutive IDRs carry different idr_pic_id ($spec)"
    else
        echo "  FAIL consecutive IDRs share an idr_pic_id, or frames are missing ($spec)"; f=$((f + 1))
    fi
    wh="$(head -1 "$src" | tr ' ' '\n' | sed -n 's/^W//p')x$(head -1 "$src" | tr ' ' '\n' | sed -n 's/^H//p')"
    for d in $DECODERS; do
        t=$((t + 1))
        got="$(dec_decode "$d" "$p.264" yuv420p "$wh" "$p.$d")"
        if [ "$(printf '%s\n' "$got" | grep -c .)" = "$n" ] && { [ -z "$ref" ] || [ "$got" = "$ref" ]; }; then
            echo "  ok   $d decodes all $n one-frame GOPs"
        else
            echo "  FAIL $d decodes $(printf '%s\n' "$got" | grep -c .) of $n one-frame GOPs," \
                 "or disagrees"
            f=$((f + 1))
        fi
        [ -z "$ref" ] && ref="$got"
    done
    echo "SUMMARY $t $f"
}

# ---------------------------------------------------------------------------
# Worker mode: run one check into its own result file, then exit 0 (so xargs
# never aborts the pool). Globals come from the exported environment.
# ---------------------------------------------------------------------------
if [ "${1:-}" = "__worker" ]; then
    res="$2"; section="$3"; fn="$4"; shift 4
    compute_config
    enc="${YAH264_ENC:?}"
    work="${YAH264_CONF_WORK:?}"
    DECODERS="${YAH264_CONF_DECODERS:-ffmpeg}"
    set +e
    { echo "SECTION $section"; "$fn" "$@"; } >"$res" 2>&1
    exit 0
fi

# ---------------------------------------------------------------------------
# Main.
# ---------------------------------------------------------------------------
enc=""
for a in "$@"; do
    case "$a" in
        --fast) YAH264_CONF_FAST=1 ;;
        *)      enc="$a" ;;
    esac
done
: "${YAH264_CONF_FAST:=0}"
enc="${enc:-$root/build/cli/y264}"
compute_config
JOBS="${YAH264_CONF_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)}"

if [ ! -x "$enc" ]; then
    echo "conformance: encoder not found at $enc (build first)" >&2
    exit 2
fi
# A few checks set Y264_* knobs, which only a dev_knobs build reads. On a
# release build, the shipped configuration, those are skipped and counted and
# every other cell runs.
case "$("$enc" --version 2>/dev/null)" in
    *"(dev knobs)"*) YAH264_CONF_DEV=1 ;;
    *) YAH264_CONF_DEV=0 ;;
esac
export YAH264_CONF_DEV
command -v ffmpeg  >/dev/null || { echo "conformance: ffmpeg required" >&2; exit 2; }
command -v ffprobe >/dev/null || { echo "conformance: ffprobe required" >&2; exit 2; }

# --- decoders ------------------------------------------------------------
# A NAMED DECODER THAT IS NOT THERE IS AN ERROR, never a silent fallback to
# ffmpeg. "conformance green with three decoders" has to mean three decoders
# ran; a run that quietly dropped two and still printed a pass is the exact
# shape of gate that stops gating without anyone noticing.
DECODERS="${YAH264_CONF_DECODERS:-ffmpeg}"
for d in $DECODERS; do
    case "$d" in
        ffmpeg) ;;
        openh264)
            [ -x "${OPENH264_DEC:-$root/tools/openh264/h264dec}" ] || {
                echo "conformance: openh264 requested but no h264dec -- run scripts/fetch_openh264.sh" >&2
                exit 2; }
            ;;
        jm)
            [ -x "$root/tools/jm/ldecod" ] || {
                echo "conformance: jm requested but no ldecod -- run scripts/fetch_jm.sh" >&2
                exit 2; }
            ;;
        *)  echo "conformance: unknown decoder '$d' (want: ffmpeg openh264 jm)" >&2; exit 2 ;;
    esac
done

y264_scratch_dir conf work
resdir="$work/results"
mkdir -p "$resdir"
export YAH264_ENC="$enc" YAH264_CONF_WORK="$work" YAH264_CONF_FAST
export YAH264_ROOT="$root"
export YAH264_CONF_DECODERS="$DECODERS"

# --- fixtures: generate once, reuse across runs --------------------------
mkdir -p "$fixdir"
genlavfi() {    # genlavfi <name> <lavfi-spec> <frames> [extra-ffmpeg-args...]
    local name="$1" spec="$2" frames="$3"; shift 3
    local out="$fixdir/$name.y4m"
    [ -f "$out" ] && return
    ffmpeg -v error -f lavfi -i "$spec" -frames:v "$frames" "$@" \
        -pix_fmt yuv420p -f yuv4mpegpipe "$out.tmp.$$"
    mv "$out.tmp.$$" "$out"
}
echo "conformance: preparing fixtures in $fixdir"
echo "conformance: fixture key = $ffident"
for geom in 320x240 176x144 210x146 178x100 62x50 16x16; do
    genlavfi "syn_$geom" "testsrc=size=$geom:rate=25" 8
done
# the encoder must run in this environment, or a refusal cell reads its failure
# (a release build refusing an inherited knob) as the refusal it wanted
if ! "$enc" --input-y4m "$fixdir/syn_16x16.y4m" --threads 1 -o "$work/preflight.264" \
        2>"$work/preflight.err"; then
    echo "conformance: $enc does not encode here:" >&2
    cat "$work/preflight.err" >&2
    exit 2
fi
genlavfi syn_motion "testsrc2=size=320x240:rate=30" 12
genlavfi syn_long   "testsrc2=size=64x48:rate=25" 560
genlavfi syn_hours  "testsrc2=size=48x48:rate=25" 17500
# geq's random() state is per slice job, and a lavfi input graph slices by core
# count, so the filter runs in the output graph on one thread
genlavfi syn_noise  "nullsrc=size=192x160:rate=25" 3 \
    -vf "geq=random(1)*256:128:128" -filter_threads 1
genlavfi syn_fade   "testsrc2=size=320x240:rate=25" 12 -vf "fade=t=out:st=0.1:d=0.4"
# A fade that is NOT the same fade everywhere: two different sources dissolved
# into one another, so the luma shift a frame-level weight can describe is right
# for part of the picture and wrong for the rest. syn_fade's uniform fade-out is
# carried whole by one weight per reference; this is the clip where --weightp 2
# has a second slot to spend and spends it.
if [ ! -f "$fixdir/syn_xfade.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=320x240:rate=25" \
        -f lavfi -i "smptebars=size=320x240:rate=25" -filter_complex \
        "[0:v]trim=end_frame=16,setpts=PTS-STARTPTS[a];[1:v]trim=end_frame=16,setpts=PTS-STARTPTS[b];[a][b]xfade=transition=fade:duration=0.4:offset=0.08" \
        -frames:v 16 -pix_fmt yuv420p -strict -1 -f yuv4mpegpipe "$fixdir/syn_xfade.y4m.tmp.$$"
    mv "$fixdir/syn_xfade.y4m.tmp.$$" "$fixdir/syn_xfade.y4m"
fi
# A horizontal pan at a non-integer 3.4 pixels per frame, for --intra-refresh:
# the motion runs across the sweep's edge, which is what its vectors must not
# do, and lands on every sub-pel phase on the way. The crop is the same pan
# at a size that is not a whole number of macroblocks.
genlavfi syn_pan      "testsrc2=size=480x240:rate=25,crop=w=320:h=240:x='t*85':y=0" 40
genlavfi syn_pan_crop "testsrc2=size=340x100:rate=25,crop=w=178:h=100:x='t*85':y=0" 40
genlavfi sc_a       "smptebars=size=176x144:rate=25" 12
genlavfi sc_b       "testsrc2=size=176x144:rate=25" 12
# Noisy black pillars beside a picture: the grain share leaves them out only
# when neighbouring lookahead frames agree, which must not move with the lead.
# The noise seed is named so the clip doesn't hang on the filter's default.
if [ ! -f "$fixdir/syn_npillar.y4m" ]; then
    ffmpeg -v error -f lavfi -i "color=black:size=320x240:rate=25" \
        -f lavfi -i "testsrc2=size=128x240:rate=25" -filter_complex \
        "[0:v]format=yuv420p,noise=alls=5:allf=t:all_seed=123457[bg];[bg][1:v]overlay=96:0:shortest=1" \
        -frames:v 16 -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/syn_npillar.y4m.tmp.$$"
    mv "$fixdir/syn_npillar.y4m.tmp.$$" "$fixdir/syn_npillar.y4m"
fi
# a cut into a slow fade up from black: a textured picture, then a lit subject
# on a black stage brightening by about 0.09 levels a frame. The slow-fade test
# the dark gate reads restarts at the cut, and must read the same at any
# lookahead lead (npillar_la1 has no cut). The dither is a fixed pattern, not
# geq's random(), whose state is per slice job and so moves with core count
if [ ! -f "$fixdir/syn_cutfade.y4m" ]; then
    ffmpeg -v error -f lavfi -i "nullsrc=size=640x480:rate=25" -vf \
        "format=yuv420p,geq=lum='if(lt(N\,30)\,30+14*sin(X*0.9)*sin(Y*1.1)\,16+(0.4+0.02*(N-30))*70*exp(-((X-320)*(X-320)+(Y-240)*(Y-240))/6000)*(1+0.5*sin(X*0.7)*sin(Y*0.9))+0.6*mod(X*7+Y*13+N*29\,10)/10)':cb=128:cr=128" \
        -frames:v 60 -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/syn_cutfade.y4m.tmp.$$"
    mv "$fixdir/syn_cutfade.y4m.tmp.$$" "$fixdir/syn_cutfade.y4m"
fi
# 4:2:2 clip (genlavfi hardcodes yuv420p, so build this one inline). Chroma is
# full-height here, exercising the 4:2:2 B-frame reconstruction path.
if [ ! -f "$fixdir/syn_422.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=176x144:rate=25" -frames:v 24 \
        -pix_fmt yuv422p -strict -1 -f yuv4mpegpipe "$fixdir/syn_422.y4m.tmp.$$"
    mv "$fixdir/syn_422.y4m.tmp.$$" "$fixdir/syn_422.y4m"
fi
# 4:4:4 clip (full-res chroma). Short on purpose: it gates the B_Skip chroma
# reconstruction path, whose direct-prediction chroma must be stored at full-res
# 16x16 geometry (origin mbx*16). 5 frames of motion at qp26 exercises B_Skip on
# non-flat chroma. Use motion content (flat chroma would hide a wrong-origin copy).
if [ ! -f "$fixdir/syn_444.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=176x144:rate=25" -frames:v 5 \
        -pix_fmt yuv444p -strict -1 -f yuv4mpegpipe "$fixdir/syn_444.y4m.tmp.$$"
    mv "$fixdir/syn_444.y4m.tmp.$$" "$fixdir/syn_444.y4m"
fi
# 16-frame 4:4:4 clip: full-length 4:4:4 + B recon-match, i.e. long enough for a
# reference-plane drift to accumulate and persist (chroma deblock corrupting a
# ref plane that later B frames predict from would show by ~frame 5). The B_Skip
# full-res fix (origin mbx*16) plus the already-format-aware chroma deblock loop
# (full-res 16-wide, 4 internal edges, luma-style filter for ChromaArrayType==3)
# make this recon-match clean at qp<=26. Still pinned to qp26: qp37/51 trip a
# separate 4:4:4 chroma quant mismatch that hits even the intra frame 0.
if [ ! -f "$fixdir/syn_444_16.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=176x144:rate=25" -frames:v 16 \
        -pix_fmt yuv444p -strict -1 -f yuv4mpegpipe "$fixdir/syn_444_16.y4m.tmp.$$"
    mv "$fixdir/syn_444_16.y4m.tmp.$$" "$fixdir/syn_444_16.y4m"
fi
# 10-bit clips (item C3-10bit). The input's sample width picks the encoder
# now, so a C420p10 fixture is the whole selection: nothing on the command line
# says 10-bit. 4:2:2 and 4:4:4 at 10 bits cross the two axes -- the chroma
# geometry is a runtime property of one library, the sample width chooses
# between two -- which is the pair a wrong cast would break.
for D10 in 420 422 444; do
    if [ ! -f "$fixdir/syn_p10_$D10.y4m" ]; then
        ffmpeg -v error -f lavfi -i "testsrc2=size=320x240:rate=30" -frames:v 12 \
            -pix_fmt "yuv${D10}p10le" -strict -1 -f yuv4mpegpipe \
            "$fixdir/syn_p10_$D10.y4m.tmp.$$"
        mv "$fixdir/syn_p10_$D10.y4m.tmp.$$" "$fixdir/syn_p10_$D10.y4m"
    fi
done
# A cropped 10-bit clip: 210x146 is neither dimension a multiple of 16, so the
# SPS crop offsets and the 10-bit sample width are exercised together.
if [ ! -f "$fixdir/syn_p10_crop.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=210x146:rate=25" -frames:v 8 \
        -pix_fmt yuv420p10le -strict -1 -f yuv4mpegpipe \
        "$fixdir/syn_p10_crop.y4m.tmp.$$"
    mv "$fixdir/syn_p10_crop.y4m.tmp.$$" "$fixdir/syn_p10_crop.y4m"
fi
# Three unrelated synthetic shots of 50 frames, so an encode with a keyint
# above 50 places scene-cut IDRs inside a GOP: the shape that left an IDR
# without a buffering period under --nal-hrd. The life filter draws a fresh
# random seed unless given one, so the third shot names its seed: unseeded,
# each machine got its own clip and a cell could fail on one and pass on the
# next.
if [ ! -f "$fixdir/syn_shots.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=352x288:rate=25" \
        -f lavfi -i "mandelbrot=size=352x288:rate=25" \
        -f lavfi -i "life=size=352x288:rate=25:mold=10:ratio=0.3:seed=1" \
        -filter_complex "[0:v]trim=end_frame=50,setpts=PTS-STARTPTS,format=yuv420p[a];[1:v]trim=end_frame=50,setpts=PTS-STARTPTS,format=yuv420p[b];[2:v]trim=end_frame=50,setpts=PTS-STARTPTS,format=yuv420p[c];[a][b][c]concat=n=3:v=1[o]" \
        -map "[o]" -f yuv4mpegpipe "$fixdir/syn_shots.y4m.tmp.$$"
    mv "$fixdir/syn_shots.y4m.tmp.$$" "$fixdir/syn_shots.y4m"
fi
# Interlaced clips (item C2-PAFF-1). tinterlace weaves two source frames into
# one, so the Y4M carries It / Ib and the CLI field-codes it without a flag --
# which is itself part of what these cells check. syn_tff_crop is 178x100: seven
# macroblock rows, an odd count, so the coded height pads to eight and the
# doubled vertical crop unit has to take the extra row back off.
if [ ! -f "$fixdir/syn_tff.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=320x240:rate=50" \
        -vf "tinterlace=mode=interleave_top,setfield=tff" -frames:v 24 \
        -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/syn_tff.y4m.tmp.$$"
    mv "$fixdir/syn_tff.y4m.tmp.$$" "$fixdir/syn_tff.y4m"
fi
if [ ! -f "$fixdir/syn_bff.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=320x240:rate=50" \
        -vf "tinterlace=mode=interleave_bottom,setfield=bff" -frames:v 24 \
        -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/syn_bff.y4m.tmp.$$"
    mv "$fixdir/syn_bff.y4m.tmp.$$" "$fixdir/syn_bff.y4m"
fi
if [ ! -f "$fixdir/syn_tff_crop.y4m" ]; then
    ffmpeg -v error -f lavfi -i "testsrc2=size=178x100:rate=50" \
        -vf "tinterlace=mode=interleave_top,setfield=tff" -frames:v 24 \
        -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/syn_tff_crop.y4m.tmp.$$"
    mv "$fixdir/syn_tff_crop.y4m.tmp.$$" "$fixdir/syn_tff_crop.y4m"
fi
if [ ! -f "$fixdir/sc_cut.y4m" ]; then
    ffmpeg -v error -i "$fixdir/sc_a.y4m" -i "$fixdir/sc_b.y4m" \
        -filter_complex "[0:v][1:v]concat=n=2:v=1" \
        -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/sc_cut.y4m.tmp.$$"
    mv "$fixdir/sc_cut.y4m.tmp.$$" "$fixdir/sc_cut.y4m"
fi
# Flash fixtures: scene A, a brief B flash, then scene A again (A..A B[..B] A..A).
# A one-frame flash must NOT force a keyframe (x264 --preset medium does not
# cut on it); a two-frame flash is
# long enough that x264 medium *does* cut, so we must too. Gates the deferred
# scene-cut / flash-suppression logic.
for FL in 1 2; do
    if [ ! -f "$fixdir/flash$FL.y4m" ]; then
        ffmpeg -v error -i "$fixdir/sc_a.y4m" -i "$fixdir/sc_b.y4m" -i "$fixdir/sc_a.y4m" \
            -filter_complex \
            "[1:v]trim=end_frame=$FL,setpts=PTS-STARTPTS[b];[0:v][b][2:v]concat=n=3:v=1" \
            -pix_fmt yuv420p -f yuv4mpegpipe "$fixdir/flash$FL.y4m.tmp.$$"
        mv "$fixdir/flash$FL.y4m.tmp.$$" "$fixdir/flash$FL.y4m"
    fi
done
# Rate-control bounds (item B-rcbounds). Longer than syn_motion because the
# cells need room: a VBV has to bind for several frames before --crf-max can be
# seen to hold, and an ABR tolerance only orders once the correction has had
# frames to act on.
genlavfi syn_rc "testsrc2=size=320x240:rate=30" 48
# Capped VBR with a buffer 2.5 frames long, threaded: every anchor of this
# clip is a large share of the buffer, so one coded on its prediction
# underflows. The fractal's detail grows with the zoom.
genlavfi syn_mandel "mandelbrot=size=320x240:rate=25" 120
# The frame file the --qpfile cells read. The forced frames are chosen to be
# placeable at the cell's own keyint AND at the --keyint 6 the determinism leg
# adds, which is a real constraint and not a formality. A forced B has to have
# room in the B run the lookahead had already started, so the one here sits
# immediately after the forced key frame where the run is empty; and the forced
# key frame sits on a multiple of 6, so that at --keyint 6 it does not cut a
# two-frame GOP whose second frame then has nothing after it to predict from.
if [ ! -f "$fixdir/qpfile_types.txt" ]; then
    printf '# frame type qp\n4 P -1\n9 P -1\n18 I -1\n19 B -1\n' > "$fixdir/qpfile_types.txt.tmp.$$"
    mv "$fixdir/qpfile_types.txt.tmp.$$" "$fixdir/qpfile_types.txt"
fi
if [ ! -f "$fixdir/qpfile_qp.txt" ]; then
    printf '# frame type qp\n4 P 33\n9 - 22\n18 I 29\n19 B 38\n' > "$fixdir/qpfile_qp.txt.tmp.$$"
    mv "$fixdir/qpfile_qp.txt.tmp.$$" "$fixdir/qpfile_qp.txt"
fi
# The live-control logs (docs/live-control.md), sized to syn_rc's 48 frames:
# a rate step down and back with a keyframe, QP limits and a zone between;
# CRF steps; and a step inside a declared VBR buffer under --nal-hrd.
if [ ! -f "$fixdir/ctl_abr.txt" ]; then
    printf '#livectl 1\n6 rate bitrate=200 maxrate=200\n12 key\n18 qp min=24 max=44\n24 zone last=31 offset=-3\n36 rate bitrate=600 maxrate=600\n' \
        > "$fixdir/ctl_abr.txt.tmp.$$"
    mv "$fixdir/ctl_abr.txt.tmp.$$" "$fixdir/ctl_abr.txt"
fi
if [ ! -f "$fixdir/ctl_crf.txt" ]; then
    printf '10 crf value=34\n20 key\n30 crf value=20\n' > "$fixdir/ctl_crf.txt.tmp.$$"
    mv "$fixdir/ctl_crf.txt.tmp.$$" "$fixdir/ctl_crf.txt"
fi
if [ ! -f "$fixdir/ctl_hrd.txt" ]; then
    printf '8 rate bitrate=250 maxrate=300 bufsize=300\n30 rate bitrate=400 maxrate=600 bufsize=600\n' \
        > "$fixdir/ctl_hrd.txt.tmp.$$"
    mv "$fixdir/ctl_hrd.txt.tmp.$$" "$fixdir/ctl_hrd.txt"
fi
S="$fixdir"      # shorthand for job specs below

# --- build the job list --------------------------------------------------
jobs=(); jobn=0
# the cells that need tests/corpus; a run without it says so at the end, since
# a green count that silently left them out reads like full coverage
corpus_skipped=()
# note a part skipped for a missing corpus clip, unless YAH264_CONF_ONLY left
# its section out anyway
skip_corpus() {   # skip_corpus <section> <label>
    if [ -n "${YAH264_CONF_ONLY:-}" ] && [[ "$1" != *"$YAH264_CONF_ONLY"* ]]; then return; fi
    corpus_skipped+=("$2")
}

add() {     # add <section> <fn> [args...]
    local res cmd a
    # YAH264_CONF_ONLY: run only the sections whose name contains it
    if [ -n "${YAH264_CONF_ONLY:-}" ] && [[ "$1" != *"$YAH264_CONF_ONLY"* ]]; then return; fi
    printf -v res '%s/%04d' "$resdir" "$jobn"; jobn=$((jobn + 1))
    printf -v cmd '%q __worker %q %q' "$SELF" "$res" "$1"; shift
    for a in "$@"; do printf -v cmd '%s %q' "$cmd" "$a"; done
    jobs+=("$cmd")
}

for geom in 320x240 176x144 210x146 178x100 62x50 16x16; do
    add "synthetic clips" check_clip "syn_$geom" "$S/syn_$geom.y4m"
done
add "synthetic clips" check_clip syn_motion "$S/syn_motion.y4m"
add "synthetic clips" check_clip syn_noise  "$S/syn_noise.y4m"
add "frame_num wrap (b-pyramid, 560 frames)" check_fnwrap "$S/syn_long.y4m"
add "frame_num wrap (b-pyramid, 560 frames)" check_fnwrap_paff "$S/syn_long.y4m"

add "long streams after one IDR" check_longgop long_closed "$S/syn_hours.y4m" "--keyint 20000 --direct temporal"
add "long streams after one IDR" check_longgop long_open   "$S/syn_hours.y4m" "--open-gop --keyint 24 --direct temporal"

add "multiple references (CAVLC IPPP)" check_clip mref3_motion    "$S/syn_motion.y4m"  "--ref 3"
add "multiple references (CAVLC IPPP)" check_clip mref5_motion    "$S/syn_motion.y4m"  "--ref 5"
add "multiple references (CAVLC IPPP)" check_clip mref4_8x8       "$S/syn_motion.y4m"  "--ref 4 --transform-8x8"
add "multiple references (CAVLC IPPP)" check_clip mref3_crop      "$S/syn_178x100.y4m" "--ref 3"
add "multiple references (CAVLC IPPP)" check_clip mref2_aq        "$S/syn_motion.y4m"  "--ref 2 --aq-strength 1.0"
# --ref 16 without a pyramid: the SPS declares at most 15 references, so the
# anchor ring must hold no more, or list 0 names a picture the decoder's
# sliding window has dropped. 120 frames fill the window.
add "multiple references (CAVLC IPPP)" check_clip mref16_ippp     "$S/syn_long.y4m"    "--cabac --bframes 0 --ref 16 --keyint 40 --frames 120"
add "multiple references (CAVLC IPPP)" check_clip mref16_flatb    "$S/syn_long.y4m"    "--cabac --bframes 1 --ref 16 --keyint 40 --frames 120"
# flat B keeps all 15 for its P frames and stops its own list 0 at 14
add "multiple references (CAVLC IPPP)" check_clip mref15_flatb    "$S/syn_long.y4m"    "--cabac --bframes 1 --ref 15 --keyint 40 --frames 120"
add "multiple references (CAVLC IPPP)" check_clip mref3_cabac     "$S/syn_motion.y4m"  "--cabac --ref 3"
add "multiple references (CAVLC IPPP)" check_clip mref5_cabac     "$S/syn_motion.y4m"  "--cabac --ref 5"
add "multiple references (CAVLC IPPP)" check_clip mref4_cabac_8x8 "$S/syn_motion.y4m"  "--cabac --ref 4 --transform-8x8"
add "multiple references (CAVLC IPPP)" check_clip mref3_cabac_crop "$S/syn_178x100.y4m" "--cabac --ref 3"

add "8x8 transform (High profile)" check_clip t8_cavlc      "$S/syn_320x240.y4m" "--transform-8x8"
add "8x8 transform (High profile)" check_clip t8_cabac      "$S/syn_320x240.y4m" "--cabac --transform-8x8"
add "8x8 transform (High profile)" check_clip t8_crop       "$S/syn_178x100.y4m" "--transform-8x8"
add "8x8 transform (High profile)" check_clip t8_motion     "$S/syn_motion.y4m"  "--transform-8x8"
add "8x8 transform (High profile)" check_clip t8_motion_cbc "$S/syn_motion.y4m"  "--cabac --transform-8x8"
add "8x8 transform (High profile)" check_clip t8_bframes    "$S/syn_motion.y4m"  "--cabac --bframes 2 --transform-8x8"

# Baseline-shaped cells: P only, 4:2:0, progressive, 8-bit. The suite is
# B-heavy because the encoder's defaults are, and the extra oracles are not
# equally capable -- openh264 decodes ONLY this shape -- so with
# YAH264_CONF_DECODERS unset these are six ordinary recon-match cells, and with
# it set they are the cells where a second and third implementation get to
# disagree with us. Without them "openh264 green" would mean "openh264 skipped
# everything".
add "baseline-shaped (multi-decoder coverage)" check_clip nob_cavlc "$S/syn_motion.y4m"  "--bframes 0"
add "baseline-shaped (multi-decoder coverage)" check_clip nob_cabac "$S/syn_motion.y4m"  "--cabac --bframes 0"
add "baseline-shaped (multi-decoder coverage)" check_clip nob_8x8   "$S/syn_motion.y4m"  "--cabac --bframes 0 --transform-8x8"
add "baseline-shaped (multi-decoder coverage)" check_clip nob_mref  "$S/syn_motion.y4m"  "--cabac --bframes 0 --ref 4"
add "baseline-shaped (multi-decoder coverage)" check_clip nob_crop  "$S/syn_178x100.y4m" "--cabac --bframes 0"
add "baseline-shaped (multi-decoder coverage)" check_clip nob_intra "$S/syn_320x240.y4m" "--cabac --bframes 0 --keyint 1"

# PAFF field pictures (items C2-PAFF-1 and C2-PAFF-2). Every one of these
# streams carries
# frame_mbs_only_flag 0 and field_pic_flag 1, which openh264 refuses at the SPS
# (docs/instruments.md section 5), so the JM is the second oracle here and the
# skip is by stream property as everywhere else. The recon is woven back into
# frames, so the comparison is the ordinary per-frame one.
add "PAFF field pictures" check_clip paff_tff_cavlc "$S/syn_tff.y4m"      "--tff --cavlc"
add "PAFF field pictures" check_clip paff_bff_cabac "$S/syn_bff.y4m"      "--bff --cabac"
add "PAFF field pictures" check_clip paff_8x8       "$S/syn_tff.y4m"      "--tff --cabac --transform-8x8"
add "PAFF field pictures" check_clip paff_8x8_cavlc "$S/syn_tff.y4m"      "--tff --cavlc --transform-8x8"
add "PAFF field pictures" check_clip paff_mref3     "$S/syn_tff.y4m"      "--tff --cabac --ref 3"
add "PAFF field pictures" check_clip paff_mref5     "$S/syn_bff.y4m"      "--bff --cabac --ref 5"
add "PAFF field pictures" check_clip paff_crop      "$S/syn_tff_crop.y4m" "--tff --cabac --transform-8x8"
add "PAFF field pictures" check_clip paff_crop_cavlc "$S/syn_tff_crop.y4m" "--tff --cavlc"
add "PAFF field pictures" check_clip paff_intra     "$S/syn_tff.y4m"      "--tff --cabac --transform-8x8 --keyint 1"
# The tight DPB window under field coding: --level 1.2 is too small for the
# wide one at this size, so the encode runs one slot per reference B. The
# sliding window then evicts at a reference pair's FIRST field, and a second
# field that still named the evicted frame lost a reference in the decode.
add "PAFF field pictures" check_clip paff_tight_tff "$S/syn_tff.y4m"      "--tff --cabac --bframes 7 --ref 1 --level 1.2"
add "PAFF field pictures" check_clip paff_tight_bff "$S/syn_bff.y4m"      "--bff --cabac --bframes 5 --ref 1 --level 1.2"
# No flag at all: the Y4M's It tag is what selects field coding, and
# --no-interlaced is what refuses to take it.
add "PAFF field pictures" check_clip paff_auto      "$S/syn_tff.y4m"      "--cabac --transform-8x8"
add "PAFF field pictures" check_clip paff_off       "$S/syn_tff.y4m"      "--cabac --no-interlaced"
add "PAFF field pictures" check_clip paff_cintra    "$S/syn_tff.y4m"      "--tff --cabac --transform-8x8 --constrained-intra"
# 16x16: one macroblock row before the pad, one FIELD macroblock row after it,
# which is the smallest field pair the encoder can build -- and a height that
# is a multiple of 4, which the doubled crop unit requires.
add "PAFF field pictures" check_clip paff_tiny      "$S/syn_16x16.y4m"    "--tff --cabac --ref 3"
# The Y4M's own It tag selects field coding with no flag at all, and B frames
# and slices now compose with it rather than narrowing it away. Both of these
# used to be refusal cells; they are cross-product cells now.
add "PAFF field pictures" check_clip paff_auto_b    "$S/syn_tff.y4m"      "--cabac --bframes 2"
add "PAFF field pictures" check_clip paff_auto_sl   "$S/syn_tff.y4m"      "--cabac --bframes 0 --slices 4"
add "PAFF field pictures" check_rc   paff_crf   "$S/syn_tff.y4m" "--tff --cabac --crf 26"
add "PAFF field pictures" check_rc   paff_abr   "$S/syn_tff.y4m" "--tff --cabac --bitrate 400"
add "PAFF field pictures" check_rc   paff_cvbr  "$S/syn_tff.y4m" "--tff --cabac --bitrate 400 --vbv-maxrate 400 --vbv-bufsize 400"
add "PAFF field pictures" check_threading paff "$S/syn_tff.y4m" "--tff --cabac --transform-8x8"

# --- open GOP (item B-opengop) ---------------------------------------------
add "open GOP" check_clip ogop_b3_cabac  "$S/syn_motion.y4m" "--open-gop --cabac --bframes 3 --keyint 4"
add "open GOP" check_clip ogop_keyint5   "$S/syn_motion.y4m" "--open-gop --cabac --keyint 5"
add "open GOP" check_clip ogop_cavlc     "$S/syn_motion.y4m" "--open-gop --cavlc --keyint 4"
add "open GOP" check_clip ogop_mref5     "$S/syn_motion.y4m" "--open-gop --cabac --ref 5 --keyint 4"
# Leading B frames under a 4-B pyramid: the key's run is coded as a hierarchy
# with no reference among it, so two of the four wait in the DPB beside a full
# reference window. Declared without them, a decoder that bumps on a full
# buffer (the JM) output them swapped once the window filled. 60 frames is
# what fills it.
add "open GOP" check_clip ogop_b4_lead   "$S/syn_long.y4m"   "--open-gop --cabac --bframes 4 --keyint 10 --frames 60"
# The same waiters on top of a 15-frame window would need 17-18 frames, past
# H.264's 16: the encode is fitted to 16 instead (fewer references).
add "open GOP" check_clip ogop_b4_ref16  "$S/syn_long.y4m"   "--open-gop --cabac --bframes 4 --ref 16 --b-adapt 0 --keyint 10 --frames 120"
add "open GOP" check_clip ogop_b14_ref1  "$S/syn_long.y4m"   "--open-gop --cabac --bframes 14 --ref 1 --b-adapt 0 --keyint 30 --frames 120"
add "threading" check_idr_ids_mt idr_ids_mt "$S/syn_motion.y4m" 8 "--cabac --bitrate 300"
add "open GOP" check_qpfile_mt ogop_qpfile_flush "$S/syn_long.y4m" 150 \
    "30 I -1\\n61 K 24\\n45 P -1\\n20 B -1\\n90 - 30\\n" "--open-gop --cabac --bframes 3 --keyint 50"
add "open GOP" check_clip ogop_nob       "$S/syn_motion.y4m" "--open-gop --cabac --bframes 0 --keyint 4"
add "open GOP" check_clip ogop_flat      "$S/syn_motion.y4m" "--open-gop --cabac --bframes 3 --b-pyramid none --keyint 4"
add "open GOP" check_clip ogop_8x8       "$S/syn_motion.y4m" "--open-gop --cabac --transform-8x8 --keyint 4"
add "open GOP" check_clip ogop_crop      "$S/syn_178x100.y4m" "--open-gop --cabac --keyint 3"
add "open GOP" check_clip ogop_tff       "$S/syn_tff.y4m"    "--open-gop --tff --cabac --keyint 4"
add "open GOP" check_clip ogop_sc        "$S/sc_cut.y4m"     "--open-gop --cabac --keyint 8"
# The recovery point is the whole claim; run it on the shapes whose reference
# lists can reach back over the key (multi-ref, the B-pyramid) and on fields.
add "open GOP" check_recovery ogop_rec_b3    "$S/syn_motion.y4m" 4 "--cabac --bframes 3"
add "open GOP" check_recovery ogop_rec_mref  "$S/syn_motion.y4m" 4 "--cabac --ref 5 --bframes 3 --transform-8x8"
add "open GOP" check_recovery ogop_rec_cavlc "$S/syn_motion.y4m" 4 "--cavlc --bframes 2"
add "open GOP" check_recovery ogop_rec_tff   "$S/syn_tff.y4m"    4 "--tff --cabac"
add "open GOP" check_ogop_cut "$S/sc_cut.y4m" 5
add "open GOP" check_rc   ogop_crf  "$S/syn_motion.y4m" "--open-gop --cabac --crf 26"
add "open GOP" check_rc   ogop_abr  "$S/syn_motion.y4m" "--open-gop --cabac --bitrate 400"
add "open GOP" check_threading ogop "$S/syn_motion.y4m" "--open-gop --cabac"

# --- intra refresh -----------------------------------------------------------
add "intra refresh" check_clip ir_cavlc  "$S/syn_pan.y4m"      "--intra-refresh --cavlc --keyint 8"
add "intra refresh" check_clip ir_cabac  "$S/syn_pan.y4m"      "--intra-refresh --cabac --ref 3 --keyint 8"
add "intra refresh" check_clip ir_8x8    "$S/syn_pan.y4m"      "--intra-refresh --cabac --transform-8x8 --keyint 6"
add "intra refresh" check_ir_mt ir_2pass_mt "$S/syn_shots.y4m"   "--intra-refresh --cabac --bitrate 500 --keyint 50"
add "intra refresh" check_clip ir_crop   "$S/syn_pan_crop.y4m" "--intra-refresh --cabac --keyint 5"
add "intra refresh" check_clip ir_slices "$S/syn_pan.y4m"      "--intra-refresh --cabac --slices 3 --keyint 8"
add "intra refresh" check_irefresh rec_cavlc "$S/syn_pan.y4m"      8  "--cavlc --ref 2"
add "intra refresh" check_irefresh rec_cabac "$S/syn_pan.y4m"      8  "--cabac --ref 4 --transform-8x8"
add "intra refresh" check_irefresh rec_crop  "$S/syn_pan_crop.y4m" 6  "--cabac --ref 2"
add "intra refresh" check_irefresh rec_slow  "$S/syn_pan.y4m"      10 "--preset slower --ref 3"
add "intra refresh" check_irefresh rec_fast  "$S/syn_pan.y4m"      10 "--preset superfast"
# a sweep longer than the picture is wide: frames that refresh no column
add "intra refresh" check_irefresh rec_long  "$S/syn_pan.y4m"      25 "--cabac"
add "intra refresh" check_rc ir_crf "$S/syn_pan.y4m" "--intra-refresh --cabac --keyint 8 --crf 26"
add "intra refresh" check_rc ir_vbv "$S/syn_pan.y4m" "--intra-refresh --cabac --keyint 8 --bitrate 300 --vbv-maxrate 300 --vbv-bufsize 150"
add "intra refresh" check_determinism ir "$S/syn_pan.y4m" "--intra-refresh --crf 26 --ref 3 --keyint 8"
add "intra refresh" check_threading ir "$S/syn_pan.y4m" "--intra-refresh --cabac"
add "intra refresh" check_irefresh_refusals "$S/syn_motion.y4m"
add "PAFF field pictures" check_determinism paff_tff "$S/syn_tff.y4m" "--tff --cabac --transform-8x8 --qp 26"
add "PAFF field pictures" check_determinism paff_bff "$S/syn_bff.y4m" "--bff --cavlc --qp 30"

# B FIELD PICTURES (item C2-PAFF-2). A B field's list 1 is the future anchor's
# same-parity field, its implicit weights are POC distances between FIELDS, and
# its co-located motion is the same-parity half of the pair's stored grid --
# none of which any cell above reaches, because PAFF-1 refused --bframes
# outright. Both direct derivations are pinned, because temporal is the one
# that reads the co-located field and spatial is the one it falls back to.
add "PAFF field pictures" check_clip paff_b2_cavlc  "$S/syn_tff.y4m"      "--tff --cavlc --bframes 2"
add "PAFF field pictures" check_clip paff_b3_cabac  "$S/syn_tff.y4m"      "--tff --cabac --bframes 3 --transform-8x8"
add "PAFF field pictures" check_clip paff_bpyr      "$S/syn_bff.y4m"      "--bff --cabac --bframes 3 --b-pyramid normal"
add "PAFF field pictures" check_clip paff_dtemp     "$S/syn_tff.y4m"      "--tff --cabac --bframes 3 --direct temporal --ref 3"
add "PAFF field pictures" check_clip paff_dspatial  "$S/syn_tff.y4m"      "--tff --cabac --bframes 3 --direct spatial"
add "PAFF field pictures" check_clip paff_b3_ref3   "$S/syn_tff.y4m"      "--tff --cabac --bframes 3 --ref 3"
# An I frame's second field is a P field predicting from its first, which is
# the one place a field reads the OTHER parity. At --keyint 1 every frame is
# such a pair, and at --ref 1 the pair's first field is the ONLY entry in the
# list, so nothing else can mask a wrong cross-parity chroma offset.
add "PAFF field pictures" check_clip paff_ip_second_field "$S/syn_tff.y4m" "--tff --cabac --keyint 1 --ref 1"
# --slices under --tff: the cuts are the FIELD's rows, and every slice after
# the first re-initialises the CABAC engine, which is where the field flag has
# to be put back.
add "PAFF field pictures" check_clip paff_slices4   "$S/syn_tff.y4m"      "--tff --cabac --slices 4 --bframes 3"
add "PAFF field pictures" check_clip paff_slices_cavlc "$S/syn_bff.y4m"   "--bff --cavlc --slices 4 --bframes 2"
add "PAFF field pictures" check_clip paff_slices_crop  "$S/syn_tff_crop.y4m" "--tff --cabac --slices 3 --bframes 3 --transform-8x8"
add "PAFF field pictures" check_threading paff_b3 "$S/syn_tff.y4m" "--tff --cabac --bframes 3"
add "PAFF field pictures" check_determinism paff_b3 "$S/syn_tff.y4m" "--tff --cabac --bframes 3 --qp 26"
add "PAFF field pictures" check_determinism paff_b3_sl "$S/syn_tff.y4m" "--tff --cabac --bframes 3 --slices 4 --qp 26"

add "implicit weighted biprediction" check_clip wp_b2_cavlc   "$S/syn_motion.y4m" "--bframes 2"
add "implicit weighted biprediction" check_clip wp_b3_cabac   "$S/syn_motion.y4m" "--cabac --bframes 3"
add "implicit weighted biprediction" check_clip wp_fade_cavlc "$S/syn_fade.y4m"   ""
add "implicit weighted biprediction" check_clip wp_fade_cabac "$S/syn_fade.y4m"   "--cabac"
add "implicit weighted biprediction" check_clip wp_fade_mref3 "$S/syn_fade.y4m"   "--ref 3"
add "implicit weighted biprediction" check_clip wp_fade_mref4 "$S/syn_fade.y4m"   "--cabac --ref 4"

add "explicit P weighted prediction" check_weightp "$S/syn_fade.y4m" "$S/syn_xfade.y4m"
add "explicit P weighted prediction" check_clip wp0_cavlc   "$S/syn_fade.y4m"  "--weightp 0"
add "explicit P weighted prediction" check_clip wp0_cabac   "$S/syn_fade.y4m"  "--cabac --ref 3 --weightp 0"
add "explicit P weighted prediction" check_clip wp0_b3      "$S/syn_motion.y4m" "--cabac --bframes 3 --ref 3 --weightp 0"
add "explicit P weighted prediction" check_clip wp2_cavlc   "$S/syn_xfade.y4m" "--ref 3 --weightp 2"
add "explicit P weighted prediction" check_clip wp2_cabac   "$S/syn_xfade.y4m" "--cabac --ref 3 --weightp 2"
add "explicit P weighted prediction" check_clip wp2_b2      "$S/syn_xfade.y4m" "--cabac --ref 4 --bframes 2 --weightp 2"
add "explicit P weighted prediction" check_clip wp2_8x8     "$S/syn_xfade.y4m" "--cabac --ref 3 --bframes 2 --transform-8x8 --weightp 2"
add "explicit P weighted prediction" check_clip wp2_fade    "$S/syn_fade.y4m"  "--cabac --ref 3 --weightp 2"
# threaded --weightp 2 without B frames: the threaded order searches a
# rectangle only on its 8x8 halves' references, and a half on the duplicate's
# plain twin names a slot the search skips. wp2_fade_t3 is the regression
# guard: at --ref 5 and up, qp 37 on this fade lands on a rectangle whose two
# halves both escaped. the other two cells are coverage
add "explicit P weighted prediction" check_clip_mt 3 wp2_fade_t3  "$S/syn_fade.y4m"  "--cabac --ref 6 --bframes 0 --weightp 2" "26 37"
add "explicit P weighted prediction" check_clip_mt 2 wp2_fade_t2  "$S/syn_fade.y4m"  "--ref 2 --bframes 0 --weightp 2" "26 37"
add "explicit P weighted prediction" check_clip_mt 3 wp2_xfade_t3 "$S/syn_xfade.y4m" "--cabac --ref 3 --bframes 0 --weightp 2" "26 37"
add "explicit P weighted prediction" check_determinism wp2_determ "$S/syn_xfade.y4m" "--cabac --ref 3 --weightp 2 --qp 26"

add "multiple references + B frames" check_clip mref3_b1        "$S/syn_motion.y4m"  "--ref 3 --bframes 1"
add "multiple references + B frames" check_clip mref3_b1_cabac  "$S/syn_motion.y4m"  "--cabac --ref 3 --bframes 1"
add "multiple references + B frames" check_clip mref3_b2        "$S/syn_motion.y4m"  "--ref 3 --bframes 2"
add "multiple references + B frames" check_clip mref3_b3_cabac  "$S/syn_motion.y4m"  "--cabac --ref 3 --bframes 3"
add "multiple references + B frames" check_clip mref4_b3_8x8    "$S/syn_motion.y4m"  "--cabac --ref 4 --bframes 3 --transform-8x8"
add "multiple references + B frames" check_clip mref3_b2_crop   "$S/syn_178x100.y4m" "--cabac --ref 3 --bframes 2"
add "multiple references + B frames" check_clip mref3_b3_keyint "$S/syn_motion.y4m"  "--cabac --ref 3 --bframes 3 --keyint 5"
add "multiple references + B frames" check_clip mref3_b2_fade   "$S/syn_fade.y4m"    "--cabac --ref 3 --bframes 2"

add "b-pyramid (hierarchical B)" check_clip bpyr_b2       "$S/syn_motion.y4m"  "--bframes 2"
add "b-pyramid (hierarchical B)" check_clip bpyr_b3_cabac "$S/syn_motion.y4m"  "--cabac --bframes 3"
add "b-pyramid (hierarchical B)" check_clip bpyr_keyint   "$S/syn_motion.y4m"  "--cabac --bframes 3 --keyint 5"
add "b-pyramid (hierarchical B)" check_clip bpyr_8x8_crop "$S/syn_178x100.y4m" "--cabac --bframes 3 --transform-8x8"

add "scene-cut detection" check_clip scenecut_cabac "$S/sc_cut.y4m" "--cabac --bframes 2 --keyint 100"
add "scene-cut detection" check_scenecut_kf "$S/sc_cut.y4m"
add "scene-cut detection" check_flash_kf "$S/flash1.y4m" 1 "one-frame flash suppressed"
add "scene-cut detection" check_flash_kf "$S/flash2.y4m" 2 "two-frame flash still cuts"
add "scene-cut detection" check_clip flash1_recon "$S/flash1.y4m" "--cabac --bframes 3 --keyint 100"
add "scene-cut detection" check_clip flash2_recon "$S/flash2.y4m" "--cabac --bframes 3 --keyint 100"

add "lookahead window" check_clip la6_b2      "$S/syn_motion.y4m" "--cabac --bframes 2 --rc-lookahead 6 --keyint 8"
add "lookahead window" check_clip la8_b3_mref "$S/syn_motion.y4m" "--cabac --bframes 3 --ref 3 --rc-lookahead 8"
add "lookahead window" check_clip la_cut      "$S/sc_cut.y4m"     "--cabac --bframes 2 --keyint 100"
add "lookahead window" check_clip badapt_b3   "$S/syn_motion.y4m" "--cabac --bframes 3 --keyint 5"
add "lookahead window" check_clip badapt_off  "$S/syn_motion.y4m" "--cabac --bframes 3 --b-adapt 0"
add "lookahead window" check_clip badapt_cut  "$S/sc_cut.y4m"     "--bframes 3 --keyint 100"
add "lookahead window" check_clip bbias_more  "$S/syn_motion.y4m" "--cabac --bframes 3 --b-bias 100"
add "lookahead window" check_clip bbias_fewer "$S/syn_motion.y4m" "--cabac --bframes 3 --b-bias -50"
add "lookahead window" check_clip bbias_none  "$S/sc_cut.y4m"     "--bframes 3 --b-bias -100 --keyint 100"
add "lookahead window" check_clip psy_off     "$S/syn_motion.y4m" "--psy-rd 0"
add "lookahead window" check_clip psy_strong  "$S/syn_motion.y4m" "--cabac --psy-rd 2.0 --bframes 2"
add "lookahead window" check_clip dtemp_b1    "$S/syn_motion.y4m" "--direct temporal --bframes 1"
add "lookahead window" check_clip dtemp_b3    "$S/syn_motion.y4m" "--cabac --direct temporal --bframes 3"
add "lookahead window" check_clip dtemp_mref  "$S/syn_motion.y4m" "--cabac --direct temporal --bframes 2 --ref 3"
add "lookahead window" check_clip dtemp_keyint "$S/syn_motion.y4m" "--cabac --direct temporal --bframes 3 --keyint 5"
# subme 6 and below encodes SATD's pick alone; CRF brings AQ in, and mb-tree at fast
for pre in fast superfast; do
    add "fast presets" check_clip "${pre}_cabac" "$S/syn_motion.y4m" "--preset $pre --cabac --bframes 3"
    add "fast presets" check_clip "${pre}_cavlc" "$S/syn_motion.y4m" "--preset $pre --cavlc --bframes 3"
    add "fast presets" check_clip "${pre}_crf"   "$S/syn_motion.y4m" "--preset $pre --bframes 3 --crf 42" 42
    add "fast presets" check_clip "${pre}_crfc"  "$S/syn_178x100.y4m" "--preset $pre --cavlc --bframes 3 --crf 42" 42
done
add "fast presets" check_clip fast_444  "$S/syn_444.y4m"     "--preset fast --bframes 3" "26"
add "fast presets" check_clip fast_p10  "$S/syn_p10_420.y4m" "--preset fast --bframes 3" "26"
add "fast presets" check_clip superfast_444 "$S/syn_444.y4m"     "--preset superfast" "26 38"
add "fast presets" check_clip superfast_p10 "$S/syn_p10_420.y4m" "--preset superfast" "26 38"
add "fast presets" check_clip fast_t2   "$S/syn_motion.y4m"  "--preset fast --trellis 2"
add "fast presets" check_clip ultrafast "$S/syn_motion.y4m"  "--preset ultrafast"
# no RDOQ: its own skip probe and trial rates
for pre in veryfast "faster --trellis 0"; do
    n="${pre%% *}_t0"
    add "no RDOQ" check_clip "${n}_cabac"   "$S/syn_motion.y4m"  "--preset $pre"
    add "no RDOQ" check_clip "${n}_cavlc"   "$S/syn_motion.y4m"  "--preset $pre --cavlc"
    add "no RDOQ" check_clip "${n}_crf"     "$S/syn_motion.y4m"  "--preset $pre --crf 36" 36
    add "no RDOQ" check_clip "${n}_crop"    "$S/syn_178x100.y4m" "--preset $pre --ref 3 --partitions all"
    add "no RDOQ" check_clip "${n}_422"     "$S/syn_422.y4m"     "--preset $pre" "26 38"
    add "no RDOQ" check_clip "${n}_444"     "$S/syn_444.y4m"     "--preset $pre" "26 38"
    add "no RDOQ" check_clip "${n}_p10"     "$S/syn_p10_420.y4m" "--preset $pre" "26 38"
    add "no RDOQ" check_clip "${n}_p10_422" "$S/syn_p10_422.y4m" "--preset $pre" "26"
    add "no RDOQ" check_clip "${n}_p10_444" "$S/syn_p10_444.y4m" "--preset $pre" "26"
    add "no RDOQ" check_clip "${n}_field"   "$S/syn_tff.y4m"     "--preset $pre --tff" "26 38"
done
# A window shorter than the B run, or a lead that turns the lookahead thread on:
# the lead may only buffer frames, never change what the window decides.
add "lookahead lead" check_same_lead la1_b3    "$S/syn_motion.y4m" 1 "--crf 23 --rc-lookahead 1 --bframes 3"
add "lookahead lead" check_same_lead la2_b3    "$S/syn_motion.y4m" 1 "--crf 23 --rc-lookahead 2 --bframes 3"
add "lookahead lead" check_same_lead la5_b3    "$S/syn_motion.y4m" 1 "--crf 23 --rc-lookahead 5 --bframes 3"
add "lookahead lead" check_same_lead la3_b0_t4 "$S/syn_motion.y4m" 4 "--crf 23 --rc-lookahead 3 --bframes 0"
add "lookahead lead" check_same_lead superfast "$S/syn_motion.y4m" 1 "--crf 23 --preset superfast"
add "lookahead lead" check_same_lead superfast_t8 "$S/syn_motion.y4m" 8 "--crf 23 --preset superfast"
# the default window too: a long lead let the walk reuse legs a lead of 0 never had
if [ -f "$root/tests/corpus/foreman_cif.y4m" ]; then
    add "lookahead lead" check_same_lead ladef_b3 "$root/tests/corpus/foreman_cif.y4m" 1 \
        "--crf 23 --bframes 3 --frames 60" "3 9"
else
    skip_corpus "lookahead lead" "lookahead lead (foreman_cif)"
fi

add "adaptive quantization (per-MB QP)" check_clip aq_p       "$S/syn_motion.y4m"  "--aq-strength 1.0"
add "adaptive quantization (per-MB QP)" check_clip aq_p_cabac "$S/syn_motion.y4m"  "--cabac --aq-strength 1.0"
add "adaptive quantization (per-MB QP)" check_clip aq_b_cabac "$S/syn_motion.y4m"  "--cabac --bframes 3 --aq-strength 0.8"
add "adaptive quantization (per-MB QP)" check_clip aq_crop    "$S/syn_178x100.y4m" "--cabac --aq-strength 1.0"

add "determinism" check_determinism base   "$S/syn_320x240.y4m"
# 4:2:2 + B frames: guards the format-aware B chroma reconstruction (a chroma
# prediction hardcoded to 4:2:0 geometry left the lower half of the 8x16 chroma
# block uninitialized, making 4:2:2+B output nondeterministic).
add "determinism" check_determinism c422_b2 "$S/syn_422.y4m" "--cabac --bframes 2"
add "determinism" check_determinism c422_b2_cavlc "$S/syn_422.y4m" "--bframes 2"
add "determinism" check_determinism c444_b1 "$S/syn_444.y4m" "--cabac --bframes 1"

# 4:4:4 + B frames: recon-match gate for the B_Skip chroma path. B_Skip stored
# only the top-left 8x8 of the full-res 16x16 chroma prediction, at origin mbx*8
# instead of mbx*16, so the encoder's committed chroma diverged from the decoder
# (which reconstructs the full direct prediction). Pinned to qp26: qp51 trips a
# separate 4:4:4 quantization mismatch unrelated to this path.
add "4:4:4 B-frame recon" check_clip c444_b1_cabac "$S/syn_444.y4m" "--cabac --bframes 1" "26"
add "4:4:4 B-frame recon" check_clip c444_b1_cavlc "$S/syn_444.y4m" "--bframes 1"        "26"
# Full-length (16-frame) 4:4:4 + B: guards against chroma-deblock reference drift
# (a wrong 4:4:4 chroma edge geometry would corrupt a ref plane and diverge ~frame 5).
add "4:4:4 B-frame recon" check_clip c444_16_b1_cabac "$S/syn_444_16.y4m" "--cabac --bframes 1" "26"
add "4:4:4 B-frame recon" check_clip c444_16_b2_cabac "$S/syn_444_16.y4m" "--cabac --bframes 2" "26"
add "4:4:4 B-frame recon" check_clip c444_16_b1_cavlc "$S/syn_444_16.y4m" "--bframes 1"        "26"

# 4:4:4 high-QP intra recon: 4:4:4 codes Cb/Cr like luma but must quantise them
# with the chroma QP (QPc), not the luma QP. QPc==QPY below QP 30, so the bug only
# bites at high QP (recon != decode on chroma from qp>=30). All-intra (--keyint 1)
# isolates it from the B path; qp51 is the worst case.
add "4:4:4 intra recon" check_clip c444_intra_cabac "$S/syn_444.y4m" "--cabac --keyint 1" "51"
add "4:4:4 intra recon" check_clip c444_intra_cavlc "$S/syn_444.y4m" "--keyint 1"         "51"

# --- 10-bit (item C3-10bit) ----------------------------------------------
# One binary, two libraries, and the y4m C tag picks between them. These cells
# are the recon-match gate on the 10-bit one: the decoder's yuv420p10le output
# has to equal the encoder's own 10-bit reconstruction, at both entropy coders,
# with B frames, with the 8x8 transform and on a cropped picture.
add "10-bit" check_clip p10_cabac  "$S/syn_p10_420.y4m" "--cabac"
add "10-bit" check_clip p10_cavlc  "$S/syn_p10_420.y4m" ""
add "10-bit" check_clip p10_b3     "$S/syn_p10_420.y4m" "--cabac --bframes 3"
add "10-bit" check_clip p10_8x8    "$S/syn_p10_420.y4m" "--cabac --transform-8x8 --bframes 3"
add "10-bit" check_clip p10_crop   "$S/syn_p10_crop.y4m" "--cabac --transform-8x8"
add "10-bit" check_clip p10_422    "$S/syn_p10_422.y4m" "--cabac --bframes 1" "26"
add "10-bit" check_clip p10_444    "$S/syn_p10_444.y4m" "--cabac --bframes 1" "26"
# --output-depth 10 on 8-bit input: the upshift path, which is the only read
# path that converts rather than copying.
add "10-bit" check_clip p10_up     "$S/syn_motion.y4m" "--cabac --bframes 3 --output-depth 10"
# CQP leaves AQ off, so the rate-controlled cells are what reach the AQ paths
# (block energy, floors, the flat psy-trellis gate) at 10 bits.
add "10-bit" check_rc p10_crf     "$S/syn_p10_420.y4m" "--cabac --bframes 3 --crf 26"
add "10-bit" check_rc p10_crf_aq2 "$S/syn_p10_420.y4m" "--cabac --bframes 3 --crf 26 --aq-mode 2"
add "10-bit" check_rc p10_cvbr    "$S/syn_p10_420.y4m" "--cabac --bframes 3 --bitrate 400 --vbv-maxrate 400 --vbv-bufsize 400"
add "10-bit" check_rc p10_up_crf  "$S/syn_motion.y4m" "--cabac --bframes 3 --crf 26 --output-depth 10"
add "10-bit" check_determinism p10_b3 "$S/syn_p10_420.y4m" "--cabac --bframes 3 --qp 26"
add "10-bit" check_threading p10 "$S/syn_p10_420.y4m" "--cabac --transform-8x8 --bframes 2"

add "threading" check_threading base "$S/syn_320x240.y4m" ""
add "threading" check_threading cbc  "$S/syn_320x240.y4m" "--cabac"
add "threading" check_threading t8   "$S/syn_320x240.y4m" "--transform-8x8"
add "threading" check_threading mix  "$S/syn_320x240.y4m" "--cabac --transform-8x8 --bframes 2"
# 4:2:2/4:4:4 reached the GOP-parallel path on 2026-08-13; before that they were
# routed to the serial encoder, so nothing here exercised the reader's chroma
# geometry under threads. These two are the guard on that.
add "threading" check_threading c422 "$S/syn_422.y4m" "--cabac --transform-8x8 --bframes 2"
add "threading" check_threading c444 "$S/syn_444.y4m" "--cabac --transform-8x8 --bframes 2"
add "threading" check_threaded_decode "$S/syn_320x240.y4m"

add "ABR rate control" check_rc abr1 "$S/syn_motion.y4m" "--bitrate 800"
add "ABR rate control" check_rc abr2 "$S/syn_motion.y4m" "--cabac --bitrate 1500 --bframes 3"

# Rate-control bounds (item B-rcbounds). check_rc grows an assertion for each
# of --crf-max and --qpfile keyed on the spec, so these cells verify the bound
# itself and not only that the flag parsed.
add "rate-control bounds" check_rc crf_max "$S/syn_rc.y4m" \
    "--crf 20 --vbv-maxrate 200 --vbv-bufsize 100 --crf-max 32"
add "rate-control bounds" check_rc ratetol_tight "$S/syn_rc.y4m" "--bitrate 400 --ratetol 0.1"
add "rate-control bounds" check_rc ratetol_inf   "$S/syn_rc.y4m" "--bitrate 400 --ratetol inf"
add "rate-control bounds" check_ratetol ratetol "$S/syn_rc.y4m" 400 48 0
# on a real clip the default and unlimited arms separate well beyond noise:
# the whole clip at 1.2 Mbit/s, where they sit 4 points apart (at 96 frames
# and 600 kbit/s the opening now lands both within 7% and 1.5 points apart)
if [ -f "$root/tests/corpus/bus_cif.y4m" ]; then
    add "rate-control bounds" check_ratetol ratetol_bus "$root/tests/corpus/bus_cif.y4m" 1200 150 1
else
    skip_corpus "rate-control bounds" "rate-control bounds (bus_cif)"
fi
add "rate-control bounds" check_rc qpfile_types "$S/syn_rc.y4m" \
    "--crf 26 --bframes 3 --qpfile $S/qpfile_types.txt"
add "rate-control bounds" check_rc qpfile_qp "$S/syn_rc.y4m" \
    "--crf 26 --bframes 3 --qpfile $S/qpfile_qp.txt"
# --zones, x264's inline plan: a fixed-QP zone and a bitrate-multiplier zone in
# one stream, under CRF and under ABR, and the two at fixed QP across QPs.
add "rate-control bounds" check_rc zones_crf "$S/syn_rc.y4m" \
    "--crf 26 --bframes 3 --zones 4,11,q=20/16,23,b=0.5"
add "rate-control bounds" check_rc zones_abr "$S/syn_rc.y4m" \
    "--bitrate 400 --bframes 3 --zones 0,7,b=2/12,19,q=34"
add "rate-control bounds" check_clip zones_cqp "$S/syn_rc.y4m" "--cabac --bframes 3 --zones 2,9,q=18/14,21,b=0.7"
# live control: the logs above run through the reference decoders, and
# check_rc reads every event back off the stats (and the HRD cell's buffer
# out of its stream)
add "live control" check_rc ctl_abr "$S/syn_rc.y4m" \
    "--bitrate 400 --vbv-maxrate 400 --vbv-bufsize 400 --bframes 3 --control $S/ctl_abr.txt"
add "live control" check_rc ctl_crf "$S/syn_rc.y4m" "--cabac --crf 26 --bframes 3 --control $S/ctl_crf.txt"
add "live control" check_rc ctl_hrd "$S/syn_rc.y4m" \
    "--bitrate 400 --vbv-maxrate 600 --vbv-bufsize 600 --bframes 3 --nal-hrd vbr --control $S/ctl_hrd.txt"
add "CRF rate control" check_rc crf1 "$S/syn_motion.y4m" "--crf 26"
add "CRF rate control" check_rc crf2 "$S/syn_motion.y4m" "--cabac --crf 22 --bframes 3"

add "VBV constrained rate" check_rc vbv "$S/syn_motion.y4m" \
    "--cabac --crf 16 --vbv-maxrate 600 --vbv-bufsize 600 --bframes 2"
add "VBV constrained rate" check_rc ccrf_keys "$S/syn_mandel.y4m" \
    "--crf 18 --vbv-maxrate 400 --vbv-bufsize 400 --keyint 24 --min-keyint 24 --scenecut 0 --bframes 3"
add "VBV constrained rate" check_vbv_mt ccrf_keys_mt "$S/syn_mandel.y4m" \
    "--crf 18 --vbv-maxrate 400 --vbv-bufsize 400 --keyint 24 --min-keyint 24 --scenecut 0 --bframes 3"
add "VBV constrained rate" check_vbv_mt ccrf_keys_10 "$S/syn_mandel.y4m" \
    "--crf 18 --vbv-maxrate 400 --vbv-bufsize 400 --keyint 24 --min-keyint 24 --scenecut 0 --bframes 3 --output-depth 10"
add "VBV constrained rate" check_vbv_mt ccrf_keys_tff "$S/syn_mandel.y4m" \
    "--crf 18 --vbv-maxrate 400 --vbv-bufsize 400 --keyint 24 --min-keyint 24 --scenecut 0 --bframes 3 --tff"
add "VBV constrained rate" check_vbv_mt vbr_short "$S/syn_mandel.y4m" \
    "--bitrate 300 --vbv-maxrate 450 --vbv-bufsize 45"

# --- nal-hrd: the buffer model written INTO the stream ---------------------
# Each of these carries its own verification: check_rc sees --nal-hrd in the
# spec and reads the declaration back with hrd_check.py, which is told nothing
# on its command line and takes BitRate, CpbSize, the initial delay and every
# removal time out of the bitstream. The cbr cell is the one that exercises
# filler, and the tff cell is the one that exercises a pic_timing per FIELD --
# two access units per input frame, one clock tick apart, with the pic_struct
# parity that says which half of the pair each one is.
add "nal-hrd" check_rc hrd_vbr "$S/syn_motion.y4m" \
    "--cabac --crf 20 --vbv-maxrate 600 --vbv-bufsize 600 --nal-hrd vbr"
add "nal-hrd" check_rc hrd_cbr "$S/syn_motion.y4m" \
    "--cabac --crf 20 --vbv-maxrate 600 --vbv-bufsize 600 --nal-hrd cbr"
add "nal-hrd" check_rc hrd_bfr "$S/syn_motion.y4m" \
    "--cabac --bitrate 800 --vbv-maxrate 800 --vbv-bufsize 800 --bframes 3 --nal-hrd cbr"
add "nal-hrd" check_rc hrd_tff "$S/syn_tff.y4m" \
    "--tff --cabac --crf 26 --vbv-maxrate 600 --vbv-bufsize 600 --nal-hrd vbr"
add "nal-hrd" check_rc hrd_sl  "$S/syn_motion.y4m" \
    "--cabac --crf 20 --vbv-maxrate 600 --vbv-bufsize 600 --slices 4 --nal-hrd vbr"
add "nal-hrd" check_hrd_mt hrd_2pass_mt "$S/syn_shots.y4m" \
    "--cabac --bitrate 800 --vbv-maxrate 1000 --vbv-bufsize 1000 --nal-hrd vbr --keyint 60"
# cbr where the cut's key and the P frames after it are tightest: at 300 and
# 800 the P frames after the cut don't fit at QP 51, and at 1400 the cut's
# key costs several times the first shot's
add "nal-hrd" check_hrd_1pass hrd_cbr_1p "$S/syn_shots.y4m" \
    "--cabac --bitrate 800 --vbv-maxrate 800 --vbv-bufsize 800 --bframes 3 --nal-hrd cbr"
add "nal-hrd" check_hrd_1pass hrd_cbr_1p_300 "$S/syn_shots.y4m" \
    "--cabac --bitrate 300 --vbv-maxrate 300 --vbv-bufsize 300 --bframes 3 --nal-hrd cbr"
add "nal-hrd" check_hrd_1pass hrd_cbr_1p_1400 "$S/syn_shots.y4m" \
    "--cabac --bitrate 1400 --vbv-maxrate 1400 --vbv-bufsize 1400 --bframes 3 --nal-hrd cbr"
add "nal-hrd" check_hrd_1pass hrd_vbr_1p "$S/syn_shots.y4m" \
    "--cabac --bitrate 600 --vbv-maxrate 800 --vbv-bufsize 800 --bframes 3 --nal-hrd vbr"

add "2-pass rate control" check_twopass base "$S/syn_motion.y4m"

# --- promoted plumbing flags ---------------------------------------------
# One line per flag that changes the stream. Each was reachable before as a
# Y264_* variable or not at all; the point of the cell is that the flag's
# stream still decodes to the encoder's own reconstruction.
add "plumbing flags" check_clip pl_aqmode1   "$S/syn_motion.y4m"  "--cabac --aq-mode 1 --aq-strength 1.0"
add "plumbing flags" check_clip pl_aqmode2   "$S/syn_motion.y4m"  "--aq-mode 2 --aq-strength 1.0"
add "plumbing flags" check_clip pl_nombtree  "$S/syn_motion.y4m"  "--cabac --bframes 3 --no-mbtree"
add "plumbing flags" check_clip pl_nodctdec  "$S/syn_motion.y4m"  "--cabac --no-dct-decimate"
add "plumbing flags" check_clip pl_nodctdec8 "$S/syn_motion.y4m"  "--cabac --transform-8x8 --no-dct-decimate"
add "plumbing flags" check_clip pl_nopskip   "$S/syn_motion.y4m"  "--cabac --no-fast-pskip"
add "plumbing flags" check_clip pl_nopskip_c "$S/syn_178x100.y4m" "--no-fast-pskip"
add "plumbing flags" check_clip pl_nopsy     "$S/syn_motion.y4m"  "--cabac --bframes 2 --no-psy"
add "plumbing flags" check_clip pl_noasm     "$S/syn_motion.y4m"  "--cabac --transform-8x8 --no-asm"
add "plumbing flags" check_twopass pl_ratios "$S/syn_motion.y4m" "--ipratio 2.0 --pbratio 1.6"
add "plumbing flags" check_twopass pl_blurs  "$S/syn_motion.y4m" "--cplxblur 5 --qblur 2"

# The literals that became flags. Every one of these writes a different slice
# header, PPS or SPS than the default does, so the cell is asking whether the
# decoder reads back exactly what the encoder reconstructed from it.
add "plumbing flags" check_clip pl_deblock_n  "$S/syn_motion.y4m"  "--cabac --deblock -3:-3"
add "plumbing flags" check_clip pl_deblock_p  "$S/syn_motion.y4m"  "--deblock 2:6"
add "plumbing flags" check_clip pl_deblock_b  "$S/syn_motion.y4m"  "--cabac --bframes 3 --deblock -6:2"
add "plumbing flags" check_clip pl_deblock_c  "$S/syn_178x100.y4m" "--cabac --transform-8x8 --deblock 1:-1"
add "plumbing flags" check_clip pl_nodeblock  "$S/syn_motion.y4m"  "--cabac --bframes 2 --no-deblock"
add "plumbing flags" check_clip pl_nodeblock4 "$S/syn_422.y4m"     "--cabac --no-deblock"
add "plumbing flags" check_clip pl_cqpo_pos   "$S/syn_motion.y4m"  "--cabac --chroma-qp-offset 6"
add "plumbing flags" check_clip pl_cqpo_neg   "$S/syn_motion.y4m"  "--chroma-qp-offset -6"
add "plumbing flags" check_clip pl_cqpo_ext   "$S/syn_motion.y4m"  "--cabac --bframes 2 --chroma-qp-offset 12"
add "plumbing flags" check_clip pl_cqpo_422   "$S/syn_422.y4m"     "--cabac --chroma-qp-offset -12"
add "plumbing flags" check_clip pl_cqpo_444   "$S/syn_444_16.y4m"  "--cabac --bframes 1 --chroma-qp-offset 4" "26"
add "plumbing flags" check_clip pl_bpyr_none  "$S/syn_motion.y4m"  "--cabac --bframes 3 --b-pyramid none"
add "plumbing flags" check_clip pl_bpyr_none2 "$S/syn_motion.y4m"  "--bframes 2 --b-pyramid none"
add "plumbing flags" check_clip pl_noweightb  "$S/syn_fade.y4m"    "--cabac --bframes 3 --no-weightb"
add "plumbing flags" check_clip pl_noweightb2 "$S/syn_motion.y4m"  "--bframes 2 --no-weightb"
add "plumbing flags" check_clip pl_spsid      "$S/syn_motion.y4m"  "--cabac --sps-id 31"
add "plumbing flags" check_clip pl_mvrange    "$S/syn_motion.y4m"  "--cabac --mvrange 32"
add "plumbing flags" check_clip pl_qpbounds   "$S/syn_motion.y4m"  "--cabac --qpmin 20 --qpmax 30"
add "plumbing flags" check_rc   pl_qprc       "$S/syn_motion.y4m"  "--cabac --bitrate 800 --qpmin 18 --qpmax 40 --qpstep 2"
add "plumbing flags" check_rc   pl_vbvinit    "$S/syn_motion.y4m"  "--cabac --bitrate 800 --vbv-maxrate 800 --vbv-bufsize 200 --vbv-init 0.4"
add "plumbing flags" check_pass3 "$S/syn_motion.y4m"

# constrained_intra_pred_flag. In a P or B slice an intra macroblock may read
# neither the samples nor the intra mode of an inter-coded neighbour, and the
# decoder derives that availability for itself, so a recon-match IS the claim:
# analysis, reconstruction and the mode predictor all have to agree with it or
# the pictures part. syn_motion is the fixture that leaves inter neighbours
# around an intra macroblock in the first place. Both entropy coders, because
# the intra mode predictor is written on two separate paths; 8x8 on both, for
# the I_8x8 half; 4:2:2 and 4:4:4, where chroma is a different shape and then
# coded like luma. syn_noise carries the cell that no other clip here produces:
# the above-left neighbour withdrawing on its own, with the top and the left
# still available, which is the only way PLANE and the three corner-reading
# 4x4 modes get refused while the block still has both edges (104-204
# macroblocks per 40 frames; the natural clips produce none).
add "constrained intra" check_clip cintra_p        "$S/syn_motion.y4m"  "--constrained-intra"
add "constrained intra" check_clip cintra_p_cabac  "$S/syn_motion.y4m"  "--cabac --constrained-intra"
add "constrained intra" check_clip cintra_b3_cabac "$S/syn_motion.y4m"  "--cabac --bframes 3 --constrained-intra"
add "constrained intra" check_clip cintra_8x8      "$S/syn_motion.y4m"  "--cabac --transform-8x8 --bframes 2 --constrained-intra"
add "constrained intra" check_clip cintra_8x8_cav  "$S/syn_motion.y4m"  "--transform-8x8 --constrained-intra"
add "constrained intra" check_clip cintra_crop     "$S/syn_178x100.y4m" "--cabac --constrained-intra"
add "constrained intra" check_clip cintra_noise    "$S/syn_noise.y4m"   "--cabac --bframes 2 --constrained-intra"
add "constrained intra" check_clip cintra_422      "$S/syn_422.y4m"     "--cabac --bframes 2 --constrained-intra" "26"
add "constrained intra" check_clip cintra_444      "$S/syn_444_16.y4m"  "--cabac --bframes 1 --constrained-intra" "26"
add "constrained intra" check_threading cintra "$S/syn_320x240.y4m" "--cabac --bframes 2 --constrained-intra"

# --slices cuts each picture into N independently decodable slices on
# macroblock-row boundaries. Every cell here asks the one question the encoder
# cannot ask itself: does a decoder that resets its prediction, its entropy
# state and its QP chain at each slice start reconstruct what we did. The
# spread is over what crosses a slice edge -- the intra mode predictor and the
# reference samples (both entropy coders, 4x4 and 8x8), the CAVLC nC and
# mb_skip_run, the CABAC contexts and the mvd/ref_idx neighbours (b3), the
# temporal-direct colocated derivation, the AQ per-macroblock QP offsets
# against the per-slice mb_qp_delta chain, and a cropped picture whose slice
# cuts land on rows the crop removes. slices3 on syn_178x100 is 7 rows over 3
# slices, i.e. an UNEVEN split, which is the case a "rows / slices" that
# divides exactly never reaches.
add "slices" check_clip slices2_cavlc   "$S/syn_motion.y4m"  "--slices 2"
add "slices" check_clip slices4_cabac   "$S/syn_motion.y4m"  "--cabac --slices 4"
add "slices" check_clip slices4_b3_8x8  "$S/syn_motion.y4m"  "--cabac --bframes 3 --transform-8x8 --slices 4"
add "slices" check_clip slices4_b3_cav  "$S/syn_motion.y4m"  "--bframes 3 --slices 4"
add "slices" check_clip slices3_crop    "$S/syn_178x100.y4m" "--cabac --slices 3"
add "slices" check_clip slices4_aq      "$S/syn_motion.y4m"  "--cabac --aq-strength 1.0 --slices 4"
add "slices" check_clip slices4_dtemp   "$S/syn_motion.y4m"  "--cabac --bframes 3 --direct temporal --ref 3 --slices 4"
add "slices" check_clip slices_row      "$S/syn_320x240.y4m" "--cabac --bframes 2 --slices 15"
add "slices" check_clip slices4_422     "$S/syn_422.y4m"     "--cabac --bframes 2 --slices 4" "26"
add "slices" check_clip slices4_444     "$S/syn_444_16.y4m"  "--cabac --bframes 1 --slices 4" "26"
add "slices" check_threading slices4 "$S/syn_320x240.y4m" "--cabac --bframes 2 --slices 4"
add "slices" check_rc_mt slices2_b7     "$S/syn_shots.y4m"   "--cabac --bframes 7 --bitrate 500 --slices 2"
add "slices" check_rc_mt slices4_b7_cav "$S/syn_shots.y4m"   "--cavlc --bframes 7 --bitrate 500 --slices 4"
add "slices" check_determinism slices4 "$S/syn_320x240.y4m" "--qp 26 --cabac --bframes 2 --slices 4"

# --profile writes a profile_idc and a constraint_set byte the stream was
# checked against, and baseline additionally turns weighted prediction off.
# Each cell asks whether a decoder that reads the header gets back what the
# encoder reconstructed under it.
add "profile" check_clip pr_baseline  "$S/syn_motion.y4m"  "--profile baseline"
add "profile" check_clip pr_baseline2 "$S/syn_178x100.y4m" "--profile baseline"
add "profile" check_clip pr_baseline3 "$S/syn_fade.y4m"    "--profile baseline"
add "profile" check_clip pr_main      "$S/syn_motion.y4m"  "--profile main --cabac --bframes 3"
add "profile" check_clip pr_main_cav  "$S/syn_motion.y4m"  "--profile main --cavlc --bframes 2"
add "profile" check_clip pr_high      "$S/syn_motion.y4m"  "--profile high --cabac --transform-8x8"
add "profile" check_clip pr_high_cqm  "$S/syn_motion.y4m"  "--profile high --cabac --cqm jvt"
add "profile" check_clip pr_high422   "$S/syn_motion.y4m"  "--profile high422 --cabac"
add "profile" check_clip pr_high422b  "$S/syn_422.y4m"     "--profile high422 --cabac --bframes 2"
add "profile" check_clip pr_high444   "$S/syn_444_16.y4m"  "--profile high444 --cabac --bframes 1" "26"
add "profile" check_profile_refusals "$S/syn_motion.y4m"

# Custom quant matrices. The fixture's lists are all different and none is
# symmetric, so a list read transposed, zig-zagged twice or into the wrong
# plane's slot reconstructs differently from what a decoder reads out of the
# SPS. The per-list cells name every list once and include a list whose
# zig-zag neighbours differ by more than 127, which the SPS writes the short
# way round modulo 256. 4x4-only and 8x8, intra and inter, both coders, 4:2:2,
# 4:4:4 and 10-bit.
CQMF="$root/tests/cqm/asym.cfg"
CQ4A="8,11,14,17,16,19,22,25,24,27,30,33,32,35,38,41"
CQ4B="12,15,18,21,13,16,19,22,14,17,20,23,15,18,21,24"
CQ4W="8,200,9,210,7,220,6,230,5,240,4,250,3,255,2,1"
CQ8A="$(python3 -c 'print(",".join(str(6 + (i % 8) * 3 + (i // 8) * 2) for i in range(64)))')"
CQ8B="$(python3 -c 'print(",".join(str(9 + (i % 8) + (i // 8) * 4) for i in range(64)))')"
CQL="--cqm4iy $CQ4A --cqm4ic $CQ4B --cqm4py $CQ4W --cqm4pc $CQ4A --cqm8iy $CQ8A --cqm8py $CQ8B"
add "quant matrices" check_clip cqm_file_cabac  "$S/syn_motion.y4m"  "--cabac --bframes 2 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_cavlc  "$S/syn_motion.y4m"  "--cavlc --bframes 2 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_intra  "$S/syn_motion.y4m"  "--cabac --keyint 1 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_intrac "$S/syn_178x100.y4m" "--cavlc --keyint 1 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_4x4    "$S/syn_motion.y4m"  "--cabac --bframes 2 --no-transform-8x8 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_tr0    "$S/syn_noise.y4m"   "--cavlc --trellis 0 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_file_tr2    "$S/syn_noise.y4m"   "--cabac --trellis 2 --bframes 2 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_list_cabac  "$S/syn_motion.y4m"  "--cabac --bframes 2 $CQL"
add "quant matrices" check_clip cqm_list_cavlc  "$S/syn_noise.y4m"   "--cavlc --bframes 1 $CQL"
add "quant matrices" check_clip cqm_list_4x4    "$S/syn_178x100.y4m" "--cavlc --no-transform-8x8 --cqm4 $CQ4W"
add "quant matrices" check_clip cqm_list_8x8    "$S/syn_motion.y4m"  "--cabac --cqm8i $CQ8A --cqm8p $CQ8B"
add "quant matrices" check_clip cqm_422         "$S/syn_422.y4m"     "--cabac --bframes 2 --cqmfile $CQMF" "26"
add "quant matrices" check_clip cqm_444         "$S/syn_444_16.y4m"  "--cabac --bframes 1 --cqmfile $CQMF" "26"
add "quant matrices" check_clip cqm_444_intra   "$S/syn_444.y4m"     "--cavlc --keyint 1 $CQL" "51"
add "quant matrices" check_clip cqm_p10         "$S/syn_p10_420.y4m" "--cabac --bframes 2 --cqmfile $CQMF"
add "quant matrices" check_clip cqm_p10_444     "$S/syn_p10_444.y4m" "--cabac --bframes 1 $CQL" "26"
add "quant matrices" check_cqm_flat "$S/syn_motion.y4m"
add "quant matrices" check_determinism cqm_file "$S/syn_motion.y4m" "--qp 26 --cabac --bframes 2 --cqmfile $CQMF"
add "quant matrices" check_determinism cqm_list "$S/syn_motion.y4m" "--crf 23 --cavlc $CQL"
add "quant matrices" check_threading cqm "$S/syn_320x240.y4m" "--cabac --bframes 2 --cqmfile $CQMF"

# Motion search modes. esa and tesa visit every whole-pel vector inside the
# search range, so their cells reach the window edges the pattern searches
# rarely touch: the picture border, the level's vertical range (--mvrange), the
# B staircase cap and the intra-refresh column cap. --no-mixed-refs pins every
# P partition to the 16x16's reference, here with several references and with
# the --weightp 2 duplicate slot in the list. All of it is encoder-side choice,
# so every cell is a recon-match against the decoders.
add "motion search modes" check_clip me_esa_cabac   "$S/syn_motion.y4m"  "--cabac --bframes 2 --ref 3 --me esa"
add "motion search modes" check_clip me_esa_cavlc   "$S/syn_178x100.y4m" "--cavlc --bframes 1 --me esa --merange 8"
add "motion search modes" check_clip me_esa_mvrange "$S/syn_motion.y4m"  "--cabac --me esa --merange 24 --mvrange 64"
add "motion search modes" check_clip me_tesa_cabac  "$S/syn_motion.y4m"  "--cabac --bframes 3 --ref 3 --me tesa"
add "motion search modes" check_clip me_tesa_sub    "$S/syn_noise.y4m"   "--cavlc --me tesa --subme 9 --partitions all"
add "motion search modes" check_clip me_tesa_field  "$S/syn_tff.y4m"     "--tff --cabac --me tesa"
add "motion search modes" check_clip me_tesa_444    "$S/syn_444_16.y4m"  "--cabac --bframes 1 --me tesa" "26"
add "motion search modes" check_clip me_esa_p10     "$S/syn_p10_420.y4m" "--cabac --bframes 2 --me esa --no-mixed-refs --ref 3"
add "motion search modes" check_irefresh me_esa_ir  "$S/syn_pan.y4m"     8  "--cabac --ref 2 --me esa"
add "motion search modes" check_clip nomix_cabac    "$S/syn_motion.y4m"  "--cabac --bframes 2 --ref 4 --no-mixed-refs"
add "motion search modes" check_clip nomix_cavlc    "$S/syn_noise.y4m"   "--cavlc --ref 3 --no-mixed-refs --subme 9 --partitions all"
add "motion search modes" check_clip nomix_wp2      "$S/syn_fade.y4m"    "--cabac --ref 3 --weightp 2 --no-mixed-refs"
add "motion search modes" check_same_stream chroma_me "$S/syn_motion.y4m" "--qp 26 --cabac --bframes 2" "--no-chroma-me"
add "lookahead lead" check_same_stream npillar_la1 "$S/syn_npillar.y4m" "--crf 23 --rc-lookahead 1 --bframes 0" "--sync-lookahead 3"
add "lookahead lead" check_same_stream npillar_la40 "$S/syn_npillar.y4m" "--crf 23" "--sync-lookahead 3"
add "lookahead lead" check_same_stream_cut cutfade_la1 "$S/syn_cutfade.y4m" "--crf 23 --rc-lookahead 1 --bframes 0" "--sync-lookahead 3" 30
add "lookahead lead" check_rc npillar "$S/syn_npillar.y4m" "--crf 23 --cabac --bframes 2"
add "motion search modes" check_determinism me_esa  "$S/syn_motion.y4m"  "--crf 23 --cabac --bframes 2 --ref 3 --me esa"
add "motion search modes" check_determinism me_tesa "$S/syn_motion.y4m"  "--crf 23 --cabac --bframes 2 --ref 3 --me tesa"
add "motion search modes" check_determinism nomix   "$S/syn_motion.y4m"  "--crf 23 --cabac --bframes 2 --ref 4 --no-mixed-refs"
add "motion search modes" check_threading me_tesa   "$S/syn_320x240.y4m" "--cabac --bframes 2 --ref 3 --me tesa --no-mixed-refs"

# The declared level, and the VUI's vertical MV bound inside it. --exact on the
# auto-level cells: the encoder's pick must be the lowest conformant one, not
# merely a legal one. The --mvrange cell is the one --strict-mv was added for.
add "level" check_level lv_auto     "$S/syn_motion.y4m"  ""                          "--exact"
add "level" check_level lv_auto_b3  "$S/syn_motion.y4m"  "--cabac --bframes 3 --ref 4" "--exact"
add "level" check_level lv_crop     "$S/syn_178x100.y4m" "--cabac"                    "--exact"
add "level" check_level lv_prof_bl  "$S/syn_motion.y4m"  "--profile baseline"         "--exact"
add "level" check_level lv_prof_m   "$S/syn_motion.y4m"  "--profile main --cabac"     "--exact"
add "level" check_level lv_prof_h   "$S/syn_motion.y4m"  "--profile high --cabac --transform-8x8" "--exact"
add "level" check_level lv_prof_422 "$S/syn_422.y4m"     "--profile high422 --cabac"  "--exact"
add "level" check_level lv_prof_444 "$S/syn_444_16.y4m"  "--profile high444 --cabac"  "--exact"
add "level" check_level lv_mvrange  "$S/syn_motion.y4m"  "--cabac --mvrange 64"       "--exact"
add "level" check_level lv_forced   "$S/syn_motion.y4m"  "--cabac --level 5.1"        ""

# Stream-level signalling: new NAL and SEI syntax beside the parameter sets and
# inside every access unit. None of it moves a sample, so what the cell asks is
# whether a decoder still reads the picture back after the new bytes are there.
add "signalling" check_clip sg_aud       "$S/syn_motion.y4m"  "--cabac --aud"
add "signalling" check_clip sg_aud_b     "$S/syn_motion.y4m"  "--cabac --bframes 3 --aud"
add "signalling" check_clip sg_picstruct "$S/syn_motion.y4m"  "--cabac --pic-struct"
add "signalling" check_clip sg_aud_ps    "$S/syn_motion.y4m"  "--cabac --bframes 2 --aud --pic-struct"
add "signalling" check_clip sg_fp_sbs    "$S/syn_motion.y4m"  "--cabac --frame-packing 3"
add "signalling" check_clip sg_fp_tb     "$S/syn_motion.y4m"  "--frame-packing 4"
add "signalling" check_clip sg_fp_alt    "$S/syn_motion.y4m"  "--cabac --frame-packing 5"
add "signalling" check_clip sg_cll       "$S/syn_motion.y4m"  "--cabac --cll 1000,400"
add "signalling" check_clip sg_mastering "$S/syn_motion.y4m"  "--cabac --mastering-display G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1)"
add "signalling" check_clip sg_hdr10     "$S/syn_motion.y4m"  "--cabac --colorprim bt2020 --transfer smpte2084 --colormatrix bt2020 --cll 1000,400 --mastering-display G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1)"
add "signalling" check_clip sg_alttrc    "$S/syn_motion.y4m"  "--cabac --alternative-transfer arib-std-b67"
add "signalling" check_clip sg_overscan  "$S/syn_motion.y4m"  "--cabac --overscan crop"
add "signalling" check_clip sg_vformat   "$S/syn_motion.y4m"  "--cabac --videoformat pal"
add "signalling" check_clip sg_vf_colour "$S/syn_motion.y4m"  "--cabac --videoformat ntsc --colorprim bt709 --transfer bt709 --colormatrix bt709"
add "signalling" check_clip sg_stitch    "$S/syn_motion.y4m"  "--cabac --bframes 3 --ref 4 --stitchable"
add "signalling" check_clip sg_fakeint   "$S/syn_motion.y4m"  "--cabac --fake-interlaced"
add "signalling" check_clip sg_fakeint_b "$S/syn_motion.y4m"  "--cabac --bframes 3 --fake-interlaced"
add "signalling" check_clip sg_fakeint_o "$S/syn_178x100.y4m" "--cabac --fake-interlaced"
add "signalling" check_clip sg_fakeint_c "$S/syn_422.y4m"     "--cabac --fake-interlaced"
add "signalling" check_clip sg_all       "$S/syn_motion.y4m"  "--cabac --bframes 2 --aud --pic-struct --stitchable --overscan show --videoformat component"
add "signalling" check_stitch_sps "$S/syn_motion.y4m"
add "level" check_level lv_stitch   "$S/syn_motion.y4m"  "--cabac --bframes 3 --ref 4 --stitchable" ""
add "level" check_level lv_fakeint  "$S/syn_motion.y4m"  "--cabac --fake-interlaced"                ""

# --- item B-partitions ------------------------------------------------------
#
# One cell per mask class. Each class leaves a DIFFERENT set of macroblock and
# sub-macroblock types reachable, and those types are syntax: mb_type,
# sub_mb_type, transform_size_8x8_flag and the motion vectors that hang off
# them. A class nobody encodes is a set of codes nobody has decoded, so the
# classes are enumerated rather than sampled -- `none` (every macroblock coded
# whole, which is the only class that exercises the 16x16-only path end to
# end), each shape family alone, and `all`. Both entropy coders, because the
# types are coded differently in each, and one B run so the B sub_mb_types are
# reached at all.
add "partitions" check_clip pt_none    "$S/syn_motion.y4m" "--cabac --bframes 2 --partitions none"
add "partitions" check_clip pt_none_v  "$S/syn_motion.y4m" "--bframes 2 --partitions none"
add "partitions" check_clip pt_p8      "$S/syn_motion.y4m" "--cabac --bframes 2 --partitions p8x8"
add "partitions" check_clip pt_p8p4    "$S/syn_motion.y4m" "--cabac --bframes 2 --partitions p8x8,p4x4"
add "partitions" check_clip pt_p8p4_v  "$S/syn_motion.y4m" "--bframes 2 --partitions p8x8,p4x4"
add "partitions" check_clip pt_b8      "$S/syn_motion.y4m" "--cabac --bframes 3 --partitions b8x8"
add "partitions" check_clip pt_intra   "$S/syn_motion.y4m" "--cabac --bframes 2 --transform-8x8 --partitions i8x8,i4x4"
add "partitions" check_clip pt_i4only  "$S/syn_motion.y4m" "--cabac --bframes 2 --no-transform-8x8 --partitions i4x4"
add "partitions" check_clip pt_all     "$S/syn_motion.y4m" "--cabac --bframes 3 --transform-8x8 --partitions all"
add "partitions" check_clip pt_all_v   "$S/syn_motion.y4m" "--bframes 3 --transform-8x8 --partitions all"
add "partitions" check_clip pt_all_422 "$S/syn_422.y4m"    "--cabac --bframes 2 --transform-8x8 --partitions all"
add "partitions" check_clip pt_none_c  "$S/syn_178x100.y4m" "--cabac --partitions none"
add "partitions" check_clip pt_noise   "$S/syn_noise.y4m"  "--cabac --bframes 2 --partitions p8x8,p4x4,i4x4"

# The three low-rate decision gates. None of them reaches a syntax element the
# cells above do not; what each one changes is WHERE a macroblock leaves the
# tournament, and the state it carries out of an early exit is exactly what a
# recon match is for. Mode 2 of the pre-ME gate needs some B slices to be
# references before it has anything extra to admit, so those cells take
# --bframes 3.
add "lowrate gates" check_clip lr_preme1  "$S/syn_motion.y4m" "--cabac --bframes 3 --b-preme-skip 1"
add "lowrate gates" check_clip lr_preme2  "$S/syn_motion.y4m" "--cabac --bframes 3 --b-preme-skip 2"
add "lowrate gates" check_clip lr_preme_v "$S/syn_motion.y4m" "--bframes 3 --b-preme-skip 2"
add "lowrate gates" check_clip lr_premoff "$S/syn_motion.y4m" "--cabac --bframes 3 --no-b-preme-skip"
add "lowrate gates" check_clip lr_ppart   "$S/syn_motion.y4m" "--cabac --bframes 2 --p-part-gate 400"
add "lowrate gates" check_clip lr_rdsurv  "$S/syn_motion.y4m" "--cabac --bframes 3 --rd-surv-rank 1"
add "lowrate gates" check_clip lr_all     "$S/syn_motion.y4m" "--cabac --bframes 3 --b-preme-skip 2 --p-part-gate 400 --rd-surv-rank 1"
add "lowrate gates" check_clip lr_422     "$S/syn_422.y4m"    "--cabac --bframes 3 --b-preme-skip 2"
add "lowrate gates" check_clip lr_odd     "$S/syn_178x100.y4m" "--cabac --bframes 3 --b-preme-skip 2"

# The input layer. Every one of these has an EXACT oracle: doing the same thing
# with ffmpeg beforehand and encoding the result must give the same bytes, so
# the cell is a cmp against a pre-processed clip rather than a decode.
add "input layer" check_raw_equiv  "$S/syn_motion.y4m"
add "input layer" check_seek_equiv "$S/syn_long.y4m"
add "input layer" check_crop_equiv "$S/syn_320x240.y4m"
add "input layer" check_clip cli_tune_still "$S/syn_motion.y4m" "--tune stillimage"
add "input layer" check_clip cli_tune_fast  "$S/syn_motion.y4m" "--tune fastdecode"
add "input layer" check_clip cli_tune_fast8 "$S/syn_motion.y4m" "--tune fastdecode --bframes 3"
add "input layer" check_clip cli_crop       "$S/syn_320x240.y4m" "--cabac --crop-rect 16,16,16,16"
add "input layer" check_clip cli_crop_422   "$S/syn_422.y4m"     "--cabac --crop-rect 16,0,16,0"

# The same three oracles at 10 bits, so the input layer and the depth dispatch
# are shown to compose rather than assumed to. The raw arm carries the depth in
# --input-csp, because a raw file has no C tag and there is no --input-depth.
add "input layer" check_raw_equiv  "$S/syn_p10_420.y4m"
add "input layer" check_raw_equiv  "$S/syn_p10_422.y4m"
add "input layer" check_seek_equiv "$S/syn_p10_420.y4m"
add "input layer" check_crop_equiv "$S/syn_p10_420.y4m"
add "input layer" check_clip cli_crop_p10 "$S/syn_p10_420.y4m" "--cabac --crop-rect 16,16,16,16"
add "input layer" check_clip cli_seek_p10 "$S/syn_p10_420.y4m" "--cabac --seek 3"

# corpus clips, if fetched (truncated in fast mode)
if compgen -G "$root/tests/corpus/*.y4m" >/dev/null; then
    for src in "$root"/tests/corpus/*.y4m; do
        base="corpus_$(basename "$src" .y4m)"
        use="$src"
        if [ "$CORPUS_FRAMES" -gt 0 ]; then
            use="$fixdir/${base}_${CORPUS_FRAMES}f.y4m"
            if [ ! -f "$use" ]; then
                ffmpeg -v error -i "$src" -frames:v "$CORPUS_FRAMES" \
                    -f yuv4mpegpipe "$use.tmp.$$" && mv "$use.tmp.$$" "$use"
            fi
        fi
        # one job per QP so the big CIF clips load-balance instead of forming
        # a serial long pole at the tail of the pool.
        for qp in $QPS; do
            add "corpus clips" check_clip "$base" "$use" "" "$qp"
        done
    done
else
    skip_corpus "corpus clips" "corpus clips"
fi

# --- run the pool --------------------------------------------------------
mode="full"; [ "$YAH264_CONF_FAST" = 1 ] && mode="fast"
echo "conformance: $jobn checks, $mode mode, -P $JOBS, decoders: $DECODERS, $([ "$YAH264_CONF_DEV" = 1 ] && echo dev-knobs || echo release) build"
[ "$jobn" -gt 0 ] || { echo "conformance: no checks selected (YAH264_CONF_ONLY='${YAH264_CONF_ONLY:-}')" >&2; exit 2; }
printf '%s\0' "${jobs[@]}" | xargs -0 -P "$JOBS" -n1 bash -c 'eval "$1"' _ || true

# --- aggregate in job order ---------------------------------------------
tests=0; fails=0; section=""
for r in "$resdir"/*; do
    [ -f "$r" ] || continue
    sec="$(sed -n 's/^SECTION //p;q' "$r")"
    if [ "$sec" != "$section" ]; then
        section="$sec"; echo "conformance: $section"
    fi
    if grep -q '^SUMMARY ' "$r"; then
        # EVERY SUMMARY line, not the last one. A job may report more than one
        # verdict, and reading only the last one DISCARDS the earlier ones. It discarded a real failure: --slices 4
        # was thread-variant while the run printed "1217/1217 passed", because
        # the carry check that followed it passed and overwrote the count.
        set -- $(awk '$1 == "SUMMARY" { t += $2; f += $3 } END { print t+0, f+0 }' "$r")
        grep -v -e '^SECTION ' -e '^SUMMARY ' -e '^DEC ' -e '^SKIPPED ' "$r" || true
        tests=$((tests + $1)); fails=$((fails + $2))
    else
        grep -v -e '^SECTION ' -e '^DEC ' -e '^SKIPPED ' "$r" || true
        echo "  FAIL (worker produced no summary)"
        tests=$((tests + 1)); fails=$((fails + 1))
    fi
done

# --- what each oracle actually covered -----------------------------------
# Printed unconditionally, because the number that matters about a multi-decoder
# gate is not "did it pass" but "how much did each decoder get to look at".
# openh264 skips every B-frame, 4:2:2, 4:4:4 and interlaced cell by design, so a
# green run with it configured still leaves most of the corpus checked by the
# other two -- and the line below is where that is visible instead of assumed.
if [ "$DECODERS" != "ffmpeg" ]; then
    echo "conformance: per-decoder coverage"
    for d in $DECODERS; do
        set -- $(cat "$resdir"/* 2>/dev/null | awk -v d="$d" '
            $1 == "DEC" && $2 == d { c += $3; s += $4; f += $5 }
            END { printf "%d %d %d\n", c, s, f }')
        echo "  $d: $1 checked, $2 skipped (cannot decode), $3 mismatched"
    done
fi

warns=$(cat "$resdir"/* 2>/dev/null | grep -c '^  WARN ' || true)
echo "conformance: $((tests - fails))/$tests passed"
if [ "${#corpus_skipped[@]}" -gt 0 ]; then
    list=$(printf '%s, ' "${corpus_skipped[@]}"); list=${list%, }
    echo "conformance: skipped ${#corpus_skipped[@]} part(s) whose clips are not in tests/corpus (scripts/fetch_corpus.sh fetches them): $list"
fi
if [ "$YAH264_CONF_DEV" = 0 ]; then
    set -- $(cat "$resdir"/* 2>/dev/null | awk '$1 == "SKIPPED" { c += $2; i += $3 } END { print c+0, i+0 }')
    echo "conformance: release build: $1 check(s) and $2 informational comparison(s) skipped, they need -Ddev_knobs=true"
fi
[ "${warns:-0}" -gt 0 ] && echo "conformance: $warns informational byte-identity WARN line(s), not failures (owner, 2026-09-25)"
[ "$fails" -eq 0 ]
