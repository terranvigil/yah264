#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""black_open_check.py - a capped rate holds its buffer when a film opens on black.

    python3 tests/black_open_check.py path/to/cli/y264

Black, then a slow fade up to a dark gradient under faint noise. Near black the
noise rounds away and codes to almost nothing. A few frames later it codes to
tens of times the bits at the same QP, so sizes learned on the first frames say
little about the next ones. The last two clips stop the fade for a while and
then go on. No stream may underflow its buffer, at one thread, where every frame
is measured, or on a thread pool.
"""
import os, random, shlex, subprocess, sys, tempfile

SCRIPTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts")
WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, BAND, N, FPS = 640, 368, 8, 110, 24
# black frames, noise added per frame of the fade, frames the fade stops for, threads, rate, cap in kbit/s
ROWS = [(68, 0.04, 0, t, f"--bitrate {r}", r * 3 // 2) for t in (1, 2) for r in (113, 122, 132, 142)] + [
    (0, 0.02, 0, 1, "--crf 18", 100), (60, 0.02, 0, 2, "--bitrate 90", 135),
    (40, 0.02, 16, 2, "--bitrate 75", 112), (40, 0.04, 16, 2, "--bitrate 160", 240)]


def clip(path, black, noise, hold):
    rng = random.Random(1)
    bell = sorted(rng.gauss(0, 1) for _ in range(256))
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for n in range(N):
            k = max(0, n - black)
            if hold:
                k = min(k, 8) + max(0, k - 8 - hold) / 3
            f.write(b"FRAME\n")
            for b in range(H // BAND):
                level = 16 + 0.4 * k * b / (H // BAND)
                tab = bytes(min(235, max(16, round(level + noise * k * g))) for g in bell)
                f.write(rng.randbytes(W * BAND).translate(tab))
            f.write(b"\x80" * (W * H // 2))


def main():
    bad = 0
    with tempfile.TemporaryDirectory(prefix="y264black") as d:
        src, out = os.path.join(d, "s.y4m"), os.path.join(d, "o.264")
        made = None
        for *shape, t, rate, cap in ROWS:
            if made != shape:
                made = shape
                clip(src, *made)
            subprocess.run(WRAP + [sys.argv[1], "--input-y4m", src, *rate.split(), "--vbv-maxrate", str(cap),
                                   "--vbv-bufsize", str(cap), "--threads", str(t), "--no-progress", "-o", out],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            r = subprocess.run([sys.executable, os.path.join(SCRIPTS, "vbv_check.py"), out, "--maxrate", str(cap),
                                "--bufsize", str(cap), "--y4m", src], stdout=subprocess.PIPE, universal_newlines=True)
            bad += r.returncode != 0
            print(f"black_open_check: {'FAIL' if r.returncode else 'ok'} (fade {shape}, {t} threads, {rate}) "
                  + r.stdout.strip().splitlines()[-1].rpartition(", min-fill ")[2])
    return int(bad > 0)


if __name__ == "__main__":
    sys.exit(main())
