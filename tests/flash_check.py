#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""flash_check.py - threads keep the weights a flash needs.

    python3 tests/flash_check.py path/to/cli/y264

A dark texture pans fast, and one frame in 8 is 25 levels brighter: the P frame
on a flash predicts from a weighted reference. With 7 B frames, 8 threads must
come within 20% of the size at 1 thread, and 3 B frames must take at least a
fifth less than none. Weights guessed from a reference's mean alone fail both.
On a full-range texture that pans faster, with every other frame twice as bright,
weights must take 40% off the size.
On scrolling text under flashes, 3 B frames may cost 5% more than none interlaced
at 14 px a frame, and must take a quarter less at 6 px. Progressive, with two frames
in four half as bright again until they clip, they must take 40% less.
"""
import os, random, shlex, subprocess, sys, tempfile
from preset_check import text, write

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N, CELL = 640, 368, 48, 8


def clip(path, top=56, sy=12, sx=4, light=lambda n, v: v + 25 * (n % 8 == 4)):
    rng = random.Random(3)
    w, h = W + N * sx, H + N * sy
    grid = [[rng.randrange(18, top) for _ in range(w // CELL + 2)] for _ in range(h // CELL + 2)]
    mix = lambda a, b, k: (a * (CELL - k) + b * k) // CELL
    wide = [[mix(r[x // CELL], r[x // CELL + 1], x % CELL) for x in range(w)] for r in grid]
    rows = [bytes(mix(a, b, y % CELL) for a, b in zip(wide[y // CELL], wide[y // CELL + 1])) for y in range(h)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for n in range(N):
            level = bytes(min(255, light(n, v)) for v in range(256))
            f.write(b"FRAME\n" + b"".join(rows[y + n * sy][n * sx:n * sx + W].translate(level) for y in range(H))
                    + b"\x80" * (W * H // 2))


def main():
    size = {}
    with tempfile.TemporaryDirectory(prefix="y264flash") as d:
        src, fast, out = os.path.join(d, "s.y4m"), os.path.join(d, "f.y4m"), os.path.join(d, "o.264")
        clip(src)
        clip(fast, 235, 0, 24, lambda n, v: 16 + max(0, v - 16) * (1 + n % 2))
        pan = {"pan": [fast], "pan0": [fast, "--weightp", "0"]}
        lit = bytes(min(255, v + 40) for v in range(256))
        gain = bytes(min(255, 16 + max(0, v - 16) * 8 // 5) for v in range(256))
        scrolls = {     # clip, options, most bytes with 3 B frames against none
            "tff": ([f.translate(lit) if k % 7 == 3 else f for k, f in enumerate(text(200, 32, N, step=14))], ["--tff"], 1.05),
            "tff6": ([f.translate(lit) if k % 8 == 4 else f for k, f in enumerate(text(200, 32, N, step=6))], ["--tff"], .75),
            "strobe": ([f.translate(gain) if k % 4 > 1 else f for k, f in enumerate(text(20, 235, N, step=14))], [], .6)}
        for name, (frames, _, _) in scrolls.items():
            write(os.path.join(d, name), frames)
        for t, b in [("1", "7"), ("8", "7"), ("1", "3"), ("1", "0")] + [(n, b) for n in scrolls for b in "30"] + [(n, "3") for n in pan]:
            clip_args = [os.path.join(d, t), *scrolls[t][1], "--threads", "1"] if t in scrolls else \
                [*pan[t], "--threads", "1"] if t in pan else [src, "--threads", t]
            subprocess.run(WRAP + [sys.argv[1], "--input-y4m", *clip_args, "--crf", "20", "--bframes", b,
                            "--no-progress", "-o", out], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            size[t, b] = os.path.getsize(out)
    bad = size["8", "7"] > 1.2 * size["1", "7"] or size["1", "3"] > 0.8 * size["1", "0"]
    bad |= size["pan", "3"] > .6 * size["pan0", "3"]
    bad |= any(size[n, "3"] > most * size[n, "0"] for n, (_, _, most) in scrolls.items())
    print(f"flash_check: {'FAIL' if bad else 'ok'} (bytes by threads, scroll or pan, and B frames: {size})")
    return int(bad)


if __name__ == "__main__":
    sys.exit(main())
