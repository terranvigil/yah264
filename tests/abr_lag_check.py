#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""abr_lag_check.py - ABR holds its rate with bursts of 7 B frames in flight.

    python3 tests/abr_lag_check.py path/to/cli/y264

A texture pans under fresh noise. B frames skip the noise at a high QP and code
it a few QP lower, at tens of times the bits, so a QP that falls on frames
nobody has measured overshoots. At 8 threads the size must land within 20% of
the target, or no further off than at one thread.
"""
import os, random, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N, CELL, FPS = 640, 368, 96, 8, 30


def clip(path, sigma):
    rng = random.Random(4)
    w, h = W + 4 * N, H + 4 * N
    grid = [[rng.randrange(40, 200) for _ in range(w // CELL + 2)] for _ in range(h // CELL + 2)]
    mix = lambda a, b, k: (a * (CELL - k) + b * k) // CELL
    wide = [[mix(r[x // CELL], r[x // CELL + 1], x % CELL) for x in range(w)] for r in grid]
    rows = [bytes(mix(a, b, y % CELL) for a, b in zip(wide[y // CELL], wide[y // CELL + 1])) for y in range(h)]
    bell = bytes(sorted(max(0, min(48, round(rng.gauss(24, sigma)))) for _ in range(256)))
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for n in range(N):
            luma = b"".join(r[4 * n:4 * n + W] for r in rows[4 * n:4 * n + H])
            noise = rng.randbytes(W * H).translate(bell)
            # no byte carries: 200 + 48 < 256
            both = int.from_bytes(luma, "little") + int.from_bytes(noise, "little")
            f.write(b"FRAME\n" + both.to_bytes(W * H, "little") + b"\x80" * (W * H // 2))


def main():
    bad = 0
    with tempfile.TemporaryDirectory(prefix="y264abrlag") as d:
        src, out = os.path.join(d, "s.y4m"), os.path.join(d, "o.264")
        for sigma, kbps in (6, 800), (12, 400):
            clip(src, sigma)
            off = {}
            for t in "1", "8":
                subprocess.run(WRAP + [sys.argv[1], "--input-y4m", src, "--bitrate", str(kbps), "--bframes", "7",
                                       "--threads", t, "--no-progress", "-o", out],
                               check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                off[t] = os.path.getsize(out) * 8 * FPS / N / 1000 / kbps - 1
            ok = abs(off["8"]) <= max(0.2, abs(off["1"]))
            bad += not ok
            print(f"abr_lag_check: {'ok' if ok else 'FAIL'} (noise {sigma}, {kbps} kbit/s: "
                  f"{off['1']:+.0%} at one thread, {off['8']:+.0%} at 8)")
    return int(bad > 0)


if __name__ == "__main__":
    sys.exit(main())
