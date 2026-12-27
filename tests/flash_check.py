#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""flash_check.py - threads keep the weights a flash needs.

    python3 tests/flash_check.py path/to/cli/y264

A dark texture pans fast, and one frame in 8 is 25 levels brighter: the P frame
on a flash predicts from a weighted reference. With 7 B frames, 8 threads must
come within 20% of the size at 1 thread. Weights guessed from the reference B
frames' mean alone take about half as much again.
"""
import os, random, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N, CELL, SY, SX = 640, 368, 48, 8, 12, 4


def clip(path):
    rng = random.Random(3)
    w, h = W + N * SX, H + N * SY
    grid = [[rng.randrange(18, 56) for _ in range(w // CELL + 2)] for _ in range(h // CELL + 2)]
    mix = lambda a, b, k: (a * (CELL - k) + b * k) // CELL
    wide = [[mix(r[x // CELL], r[x // CELL + 1], x % CELL) for x in range(w)] for r in grid]
    rows = [bytes(mix(a, b, y % CELL) for a, b in zip(wide[y // CELL], wide[y // CELL + 1])) for y in range(h)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for n in range(N):
            level = bytes(min(255, v + 25 * (n % 8 == 4)) for v in range(256))
            f.write(b"FRAME\n" + b"".join(rows[y + n * SY][n * SX:n * SX + W].translate(level) for y in range(H))
                    + b"\x80" * (W * H // 2))


def main():
    size = {}
    with tempfile.TemporaryDirectory(prefix="y264flash") as d:
        src, out = os.path.join(d, "s.y4m"), os.path.join(d, "o.264")
        clip(src)
        for t in ("1", "8"):
            subprocess.run(WRAP + [sys.argv[1], "--input-y4m", src, "--crf", "20", "--bframes", "7", "--threads", t,
                            "--no-progress", "-o", out], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            size[t] = os.path.getsize(out)
    bad = size["8"] > 1.2 * size["1"]
    print(f"flash_check: {'FAIL' if bad else 'ok'} ({size['1']} bytes at 1 thread, {size['8']} at 8)")
    return int(bad)


if __name__ == "__main__":
    sys.exit(main())
