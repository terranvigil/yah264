#!/usr/bin/env bash
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# pipe_window_check.sh - a piped Y4M longer than (threads + 1) x keyint must
# finish, and its stream must decode to every input frame. Whether it codes the
# same bitstream as the same file read by path is reported as INFO only:
# repeatable byte-exact output is not a requirement (owner, 2026-09-25), and
# the regression this guards is the hang, not the bytes.
#
# A pipe has no length, so the threaded path learns GOP boundaries as it reads
# them and narrows its read-ahead window to (workers + 1) x 16 frames once the
# split is decided. A worker that finished a GOP and waited for the next
# boundary did not count as starved, so the reader parked at the window with the
# boundary a keyint away: `ffmpeg ... | y264 --input-y4m -` hung at any thread
# count whose window was below keyint, which is every default on a machine with
# fewer than ~15 cores. The shipped build only met pipes at 18 threads, where the
# window happens to exceed keyint, so nothing caught it until 2026-09-24.
#
# Tiny synthetic frames keep it to seconds; the alarm turns a hang into a FAIL.
# The larger clip is there for the CLI's frame store: it fills several of the
# blocks frames are carved from, so blocks are reused, trimmed and freed.
#
#   scripts/pipe_window_check.sh [build-dir]
set -u
BUILD=${1:-build}
Y=$BUILD/cli/y264
command -v ffmpeg >/dev/null && command -v ffprobe >/dev/null || { echo ">> pipe window check skipped (no ffmpeg/ffprobe)"; exit 0; }
[ -x "$Y" ] || { echo "pipe window check: no binary at $Y"; exit 1; }

work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
NF=420
clip=$work/clip.y4m
ffmpeg -v error -f lavfi -i testsrc2=size=192x144:rate=30 -frames:v "$NF" \
    -pix_fmt yuv420p "$clip" &&
ffmpeg -v error -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 240 \
    -pix_fmt yuv420p "$work/blocks.y4m" || { echo "pipe window check: clip generation failed"; exit 1; }

# TEST_WRAP (make test) runs the binary under an emulator, which is slower, so
# the hang alarm is longer there
read -r -a wrap <<< "${TEST_WRAP:-}"
alarm=60; [ ${#wrap[@]} -gt 0 ] && alarm=600
fail=0
for spec in "clip 1 $NF" "clip 2 $NF" "clip 4 $NF" "blocks 1 240 --preset superfast" "blocks 4 240 --preset superfast"; do
    read -r name t want opt <<< "$spec"
    in=$work/$name.y4m
    perl -e '$t = shift; alarm $t; exec @ARGV' "$alarm" ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m - --threads "$t" --keyint 100 $opt \
        -o "$work/pipe.264" --quiet --no-progress < <(cat "$in") >/dev/null 2>"$work/err"
    rc=$?
    ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m "$in" --threads "$t" --keyint 100 $opt \
        -o "$work/file.264" --quiet --no-progress >/dev/null 2>"$work/ferr"
    frc=$?
    if [ $rc -eq 142 ]; then
        echo "FAIL $name, threads $t: the piped encode hung"; fail=1
    elif [ $rc -ne 0 ] || [ ! -s "$work/pipe.264" ]; then
        echo "FAIL $name, threads $t: the piped encode exited $rc: $(head -1 "$work/err")"; fail=1
    elif [ $frc -ne 0 ] || [ ! -s "$work/file.264" ]; then
        echo "FAIL $name, threads $t: the file encode exited $frc: $(head -1 "$work/ferr")"; fail=1
    else
        nf=$(ffprobe -v error -count_frames -select_streams v:0 \
            -show_entries stream=nb_read_frames -of csv=p=0 "$work/pipe.264" 2>/dev/null)
        if [ "${nf:-0}" != "$want" ]; then
            echo "FAIL $name, threads $t: the piped stream decodes to ${nf:-0} frames, want $want"; fail=1
        elif ! cmp -s "$work/pipe.264" "$work/file.264"; then
            if [ "$t" = 1 ]; then       # one thread must repeat (owner, 2026-09-25)
                echo "FAIL $name, threads 1: pipe and file bitstreams differ"; fail=1
            else
                echo "INFO $name, threads $t: pipe and file bitstreams differ (not a failure)"
            fi
        fi
    fi
    rm -f "$work/pipe.264" "$work/file.264"
done
# A read-ahead window overridden below --keyint (Y264_STREAM_WINDOW). One
# thread, and a split forced onto more workers than the window holds GOPs,
# both wait for the split to be decidable before any worker exists; they
# used to park the reader at the window and wait forever (2026-09-29).
# The window is a memory bound every build reads; the forced split is a dev
# knob, so a release binary skips that case, and a skip exits 2 rather than
# reading as a pass.
dev=0; ${wrap[@]+"${wrap[@]}"} "$Y" --version 2>/dev/null | grep -q "(dev knobs)" && dev=1
skipped=0
for spec in "1 30" "1 1" "4 30 Y264_GOP_FORCE_G=4"; do
    set -- $spec
    if [ -n "${3:-}" ] && [ "$dev" = 0 ]; then
        echo "SKIP the forced-split window case: it needs a -Ddev_knobs=true build"
        skipped=$((skipped + 1))
        continue
    fi
    t=$1 w=$2 extra=${3:-}
    perl -e '$t = shift; alarm $t; exec @ARGV' "$alarm" env Y264_STREAM_WINDOW="$w" $extra \
        ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m - \
        --threads "$t" --keyint 100 -o "$work/pipe.264" --quiet --no-progress \
        < <(cat "$clip") >/dev/null 2>"$work/err"
    rc=$?
    if [ $rc -eq 142 ]; then
        echo "FAIL threads $t window $w ${extra}: the piped encode hung"; fail=1
    elif [ $rc -ne 0 ] || [ ! -s "$work/pipe.264" ]; then
        echo "FAIL threads $t window $w ${extra}: the piped encode exited $rc: $(head -1 "$work/err")"; fail=1
    fi
    rm -f "$work/pipe.264"
done
# One thread fills the store with (1 + 1) x keyint = 120 frames before the
# encode starts, then narrows the window to 32. The store must shrink with it.
if [ "$dev" = 1 ]; then
    perl -e '$t = shift; alarm $t; exec @ARGV' "$alarm" env Y264_GOP_TRACE=1 \
        ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m - --threads 1 --keyint 60 --preset superfast -o /dev/null \
        --quiet --no-progress < <(cat "$work/blocks.y4m") >/dev/null 2>"$work/err"
    rc=$?
    held=$(sed -n 's/^gop-trace eof .* held //p' "$work/err")
    if [ $rc -eq 142 ]; then
        echo "FAIL the frame store check: the piped encode hung"; fail=1
    elif [ $rc -ne 0 ]; then
        echo "FAIL the frame store check: the piped encode exited $rc: $(grep -v '^gop-trace' "$work/err" | head -1)"; fail=1
    elif [ -z "$held" ] || [ "$held" -gt 100 ]; then
        echo "FAIL the frame store holds ${held:-?} frames at the end of a pipe, want 100 at most"; fail=1
    fi
else
    echo "SKIP the frame store check: it needs a -Ddev_knobs=true build"
    skipped=$((skipped + 1))
fi
# --frames bounds the window: 120 frames of 720p are over this limit and 10 aren't.
for t in 1 4; do
    perl -e '$t = shift; alarm $t; exec @ARGV' "$alarm" env Y264_MAX_INPUT_MB=100 \
        ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m - --frames 10 --threads $t --keyint 60 --preset superfast \
        -o "$work/lim.264" --quiet --no-progress < <(cat "$work/blocks.y4m") >/dev/null 2>"$work/err"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "FAIL --frames 10 under a memory limit, threads $t: exited $rc: $(head -1 "$work/err")"; fail=1
    fi
done
# A piped 2160p encode at --threads 0 with no memory override. The input
# pre-check used to price (threads + 1) x keyint frames of input, which on a
# box with many cores is more than half of physical RAM at 2160p, and refused
# to start; the store that actually bounds the input is capped far below it.
#
# The store never goes below two GOPs, which at the default keyint is 500
# frames of 2160p, 5.8 GiB, and the limit is half of physical RAM. Under
# 16 GiB the encoder is right to refuse, so the leg is skipped there and says so.
uhd=$work/uhd.y4m
uhd_note="a piped 2160p auto-thread encode finish"
ram_kb=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null)
[ -n "$ram_kb" ] || ram_kb=$(( $(sysctl -n hw.memsize 2>/dev/null || echo 0) / 1024 ))
if [ "$ram_kb" -gt 0 ] && [ "$ram_kb" -lt $((16 * 1024 * 1024)) ]; then
    echo "INFO 2160p piped leg skipped: $((ram_kb / 1024)) MiB of RAM is under the 16 GiB it needs (not a failure)"
    uhd_note="the piped 2160p leg was SKIPPED for RAM"
else
    ffmpeg -v error -f lavfi -i testsrc2=size=3840x2160:rate=30 -frames:v 12 \
        -pix_fmt yuv420p "$uhd" || { echo "pipe window check: 2160p clip generation failed"; exit 1; }
    perl -e '$t = shift; alarm $t; exec @ARGV' "$((alarm * 2))" env -u Y264_MAX_INPUT_MB \
        ${wrap[@]+"${wrap[@]}"} "$Y" --input-y4m - \
        --threads 0 -o "$work/uhd.264" --quiet --no-progress < <(cat "$uhd") >/dev/null 2>"$work/err"
    rc=$?
    if grep -q 'cgroup limit' "$work/err"; then
        echo "INFO 2160p piped leg skipped: refused under this cgroup's memory limit (not a failure)"
        uhd_note="the piped 2160p leg was SKIPPED for RAM"
    elif [ $rc -ne 0 ] || [ ! -s "$work/uhd.264" ]; then
        echo "FAIL 2160p piped at --threads 0: exited $rc: $(head -1 "$work/err")"; fail=1
    fi
fi
[ $fail -eq 0 ] || exit 1
if [ $skipped -gt 0 ]; then
    echo ">> pipe window check: threads 1/2/4 finish and decode to every frame; small window overrides and $uhd_note; the forced-split and frame store cases were SKIPPED (release build)"
    exit 2
fi
echo ">> pipe window check: threads 1/2/4 finish and decode to every frame; the frame store shrinks with the window; small window overrides and $uhd_note"
