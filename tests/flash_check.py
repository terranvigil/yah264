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
Every other frame 2.5 times as bright is more than a weight can carry. It must not
cost three times the steady pan, or four times with one reference, or 2.2 times while
the picture fades in or on a smooth texture. A fade from black over a pan must not
cost a tenth more with 5 references than with one, a slower one 22% more at
the default 3 over 18 textures, or one on a flat picture 40% more with 5. One frame in three dimmed to
0.4 must cost a tenth less than none, and to 0.47 no more. Three frames in six twice
as bright must not cost 2.2 times none. Light that falls and rises again over five
frames must not cost 25% more, or 4.5 times on a smooth texture, or over four at
slow a tenth more over six textures.
On scrolling text under flashes, 3 B frames may cost 5% more than none interlaced
at 14 px a frame, and must take a quarter less at 6 px. Progressive, with two frames
in four half as bright again until they clip, they must take 40% less.
"""
import os, random, shlex, subprocess, sys, tempfile
from preset_check import text, write

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 640, 368, 48


def clip(path, top=56, sy=12, sx=4, light=lambda n, v: v + 25 * (n % 8 == 4), cell=8, seed=3):
    rng = random.Random(seed)
    w, h = W + N * sx, H + N * sy
    grid = [[rng.randrange(18, top) for _ in range(w // cell + 2)] for _ in range(h // cell + 2)]
    mix = lambda a, b, k: (a * (cell - k) + b * k) // cell
    wide = [[mix(r[x // cell], r[x // cell + 1], x % cell) for x in range(w)] for r in grid]
    rows = [bytes(mix(a, b, y % cell) for a, b in zip(wide[y // cell], wide[y // cell + 1])) for y in range(h)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for n in range(N):
            level = bytes(min(255, light(n, v)) for v in range(256))
            f.write(b"FRAME\n" + b"".join(rows[y + n * sy][n * sx:n * sx + W].translate(level) for y in range(H))
                    + b"\x80" * (W * H // 2))


def gain(k):
    return lambda n, v: round(16 + max(0, v - 16) * k(n))


ONE, STROBE = gain(lambda n: 1), gain(lambda n: 1 + 1.5 * (n % 2))
RISE, SLOW = gain(lambda n: min(1, n / 24)), gain(lambda n: min(1, n / 40))
PAIRS = [   # clip, its light and options, the light and options to compare with, most bytes against that,
            # textures to sum where one decides by luck
    ((110, 6, 24), STROBE, [], ONE, [], 3),
    ((110, 6, 24), STROBE, ["--ref", "1"], ONE, ["--ref", "1"], 4),
    ((220, 0, 5), gain(lambda n: (.4 + .6 * min(1, n / 40)) * (1 if n % 2 else .4)), [],
     gain(lambda n: .4 + .6 * min(1, n / 40)), [], 2.2),
    ((110, 0, 9, 32), STROBE, [], ONE, [], 2.2),
    ((220, 0, 24), RISE, ["--ref", "5", "--bframes", "0"], RISE, ["--ref", "1", "--bframes", "0"], 1.1),
    ((220, 0, 3), SLOW, [], SLOW, ["--ref", "1"], 1.22, 18),
    ((20, 0, 0), lambda n, v: max(0, v - 18 + n), ["--ref", "5", "--bframes", "0"],
     lambda n, v: max(0, v - 18 + n), ["--ref", "1", "--bframes", "0"], 1.4),
    ((220, 0, 5), gain(lambda n: .4 if n % 3 == 2 else 1), [], ONE, [], .9),
    ((220, 0, 5), gain(lambda n: .47 if n % 3 == 2 else 1), [], ONE, [], 1),
    ((110, 6, 24), gain(lambda n: 1 + (n % 6 > 2)), [], ONE, [], 2.2),
    ((110, 6, 24), gain(lambda n: (1, .72, .28, .28, .72)[n % 5]), ["--ref", "5", "--bframes", "0"],
     ONE, ["--ref", "5", "--bframes", "0"], 1.25),
    ((110, 6, 24), gain(lambda n: (1, .6, .2, .6)[n % 4]), ["--preset", "slow"], ONE, ["--preset", "slow"], 1.1, 6),
    ((110, 0, 9, 32), gain(lambda n: (1, .65, .4, .25, .5)[n % 5]), ["--ref", "5", "--bframes", "0"],
     ONE, ["--ref", "5", "--bframes", "0"], 4.5)]


def encode(out, *args):
    subprocess.run(WRAP + [sys.argv[1], "--crf", "20", "--no-progress", "-o", out, "--input-y4m", *args],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return os.path.getsize(out)


def main():
    size = {}
    with tempfile.TemporaryDirectory(prefix="y264flash") as d:
        src, fast, out = os.path.join(d, "s.y4m"), os.path.join(d, "f.y4m"), os.path.join(d, "o.264")
        clip(src)
        clip(fast, 235, 0, 24, lambda n, v: 16 + max(0, v - 16) * (1 + n % 2))
        pan = {"pan": [fast], "pan0": [fast, "--weightp", "0"]}
        lit = bytes(min(255, v + 40) for v in range(256))
        flash = bytes(min(255, 16 + max(0, v - 16) * 8 // 5) for v in range(256))
        scrolls = {     # clip, options, most bytes with 3 B frames against none
            "tff": ([f.translate(lit) if k % 7 == 3 else f for k, f in enumerate(text(200, 32, N, step=14))], ["--tff"], 1.05),
            "tff6": ([f.translate(lit) if k % 8 == 4 else f for k, f in enumerate(text(200, 32, N, step=6))], ["--tff"], .75),
            "strobe": ([f.translate(flash) if k % 4 > 1 else f for k, f in enumerate(text(20, 235, N, step=14))], [], .6)}
        for name, (frames, _, _) in scrolls.items():
            write(os.path.join(d, name), frames)
        for t, b in [("1", "7"), ("8", "7"), ("1", "3"), ("1", "0")] + [(n, b) for n in scrolls for b in "30"] + [(n, "3") for n in pan]:
            clip_args = [os.path.join(d, t), *scrolls[t][1], "--threads", "1"] if t in scrolls else \
                [*pan[t], "--threads", "1"] if t in pan else [src, "--threads", t]
            size[t, b] = encode(out, *clip_args, "--bframes", b)
        ratio = []
        for shape, light, opts, ref_light, ref_opts, most, *count in PAIRS:
            f, n = os.path.join(d, "pair"), []
            for k, o in (light, opts), (ref_light, ref_opts):
                n.append(0)
                for seed in range(3, 3 + sum(count or [1])):
                    clip(f, *shape[:3], k, *shape[3:], seed=seed)
                    n[-1] += encode(out, f, "--threads", "1", *o)
            ratio.append((round(n[0] / n[1], 2), most))
    bad = size["8", "7"] > 1.2 * size["1", "7"] or size["1", "3"] > 0.8 * size["1", "0"]
    bad |= size["pan", "3"] > .6 * size["pan0", "3"]
    bad |= any(r > most for r, most in ratio)
    bad |= any(size[n, "3"] > most * size[n, "0"] for n, (_, _, most) in scrolls.items())
    print(f"flash_check: {'FAIL' if bad else 'ok'} (bytes by threads, scroll or pan, and B frames: {size}, ratio and limit: {ratio})")
    return int(bad)


if __name__ == "__main__":
    sys.exit(main())
