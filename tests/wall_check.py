#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""wall_check.py - a smooth wall keeps its share of the bits beside a moving texture.

    python3 tests/wall_check.py path/to/cli/y264

Later frames predict from the texture better than from the wall's faint noise,
so mb-tree favors the texture. On average over the clips the wall must still
come out clearly closer to its gradient than the texture does to its source.
The 8-bit and 10-bit encoders are both checked.
"""
import math, os, random, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, WALL, N, SKIP = 320, 192, 128, 48, 24     # SKIP: frames coded before the measured ones
CASES = [(depth, crf, seed) for depth in (8, 10) for crf in (26, 34) for seed in (1, 2, 3, 4)]
LEAST = {26: 1.9, 34: 4.5}      # dB


def clip(path, seed):
    """frames of a gradient under noise on the left and an 8x8-block texture
    panning 2 px a frame on the right, and the gradient without its noise"""
    rng = random.Random(seed)
    grad = [[70 + 30 * x / W + 20 * y / H for x in range(WALL)] for y in range(H)]
    cells = [[rng.randrange(40, 216) for _ in range((W + 2 * N) // 8 + 1)] for _ in range(H // 8)]
    tex = [bytes(c for c in row for _ in range(8)) for row in cells]
    bell = [rng.gauss(0, 1) for _ in range(9973)]
    frames = []
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F30:1 Ip A1:1 C420jpeg\n" % (W, H))
        for i in range(N):
            rows = []
            for y in range(H):
                k = rng.randrange(len(bell) - WALL)
                rows.append(bytes(round(g + b) for g, b in zip(grad[y], bell[k:k + WALL]))
                            + tex[y // 8][2 * i:2 * i + W - WALL])
            frames.append(b"".join(rows))
            f.write(b"FRAME\n" + frames[-1] + b"\x80" * (W * H // 2))
    return grad, frames


def lead(rec, grad, frames):
    """luma PSNR of the wall against its gradient, less the texture's against its source"""
    rec = rec[rec.index(b"\n") + 1:]
    size = len(rec) // N
    wide = size // (W * H * 3 // 2)     # bytes a sample
    wall = tex = 0.0
    for i in range(SKIP, N):
        at = i * size + len(b"FRAME\n")
        pic = rec[at:at + W * H * wide]
        luma = pic if wide == 1 else [v / 4 for v in memoryview(pic).cast("H")]
        for y in range(H):
            row, src = luma[y * W:(y + 1) * W], frames[i][y * W:(y + 1) * W]
            wall += sum((a - b) ** 2 for a, b in zip(row, grad[y]))
            tex += sum((a - b) ** 2 for a, b in zip(row[WALL:], src[WALL:]))
    return 10 * math.log10(tex / (W - WALL) / (wall / WALL))


def main():
    got = {}
    with tempfile.TemporaryDirectory(prefix="yah264-wall-") as d:
        src, rec = os.path.join(d, "s.y4m"), os.path.join(d, "r.y4m")
        for depth, crf, seed in CASES:
            made = clip(src, seed)
            subprocess.run(WRAP + [sys.argv[1], "--input-y4m", src, "--crf", str(crf), "--output-depth", str(depth),
                                   "--threads", "1", "--no-progress", "--dump-recon", rec, "-o", os.path.join(d, "o.264")],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            with open(rec, "rb") as f:
                got.setdefault((depth, crf), []).append(lead(f.read(), *made))
    bad = 0
    for (depth, crf), v in got.items():
        mean = sum(v) / len(v)
        bad += mean < LEAST[crf]
        print(f"wall_check: {'FAIL' if mean < LEAST[crf] else 'ok'} ({depth}-bit, CRF {crf}) the wall leads "
              f"the texture by {mean:.2f} dB, at least {LEAST[crf]} (clips {min(v):.2f} to {max(v):.2f})")
    return int(bad > 0)


if __name__ == "__main__":
    sys.exit(main())
