#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""preset_check.py - --mbtree and --no-mbtree, and rate control without mb-tree.

    python3 tests/preset_check.py path/to/cli/y264

On synthetic clips, no corpus and no ffmpeg needed:

- the last of --mbtree and --no-mbtree wins, and the settings SEI reports
  whether mb-tree ran;
- with no mb-tree, ABR opens at 8 threads on the QP it opens on at 1.
"""
import json, os, random, re, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H = 352, 288


def clip(path, noise, tail):
    """`noise` full-swing noise frames, then `tail` frames of a panning ramp"""
    rng = random.Random(1)
    chroma = bytes([128]) * (W * H // 2)
    ramp = [bytes((c * 3 + r * 5 + ((c * r) >> 4)) & 0xFF for c in range(W + 2 * tail)) for r in range(H)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for _ in range(noise):
            f.write(b"FRAME\n" + rng.randbytes(W * H) + chroma)
        for n in range(tail):
            f.write(b"FRAME\n" + b"".join(r[2 * n:2 * n + W] for r in ramp) + chroma)


def grain(path, amps):
    """one frame per entry of amps: a still ramp plus noise of that range"""
    rng = random.Random(1)
    chroma = bytes([128]) * (W * H // 2)
    ramp = int.from_bytes(bytes(((c * 3 + r * 5) >> 3) & 127 for r in range(H) for c in range(W)), "little")
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for amp in amps:
            noise = rng.randbytes(W * H).translate(bytes(v % amp for v in range(256)))
            f.write(b"FRAME\n" + (ramp + int.from_bytes(noise, "little")).to_bytes(W * H, "little") + chroma)


def encode(enc, src, *args):
    r = subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", *args, "-o", "-"],
                       capture_output=True, check=True)
    m = re.search(rb"mbtree=(\d)", r.stdout)
    return r.stdout, int(m[1]) if m else None


def main():
    enc, bad = sys.argv[1], 0

    def check(ok, what):
        nonlocal bad
        bad += not ok
        print(("ok   " if ok else "FAIL ") + what)

    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "pan.y4m")
        clip(src, 0, 24)
        strip = lambda s: re.sub(rb"mbtree=\d", b"", s)

        def switch(on, off, what):
            check(on[1] == 1 and off[1] == 0, f"{what}, SEI: mbtree={on[1]} on, {off[1]} off")
            check(strip(on[0]) != strip(off[0]), f"{what}: mb-tree changes the encode")

        vf = ("--preset", "veryfast", "--crf", "26")
        on, off = encode(enc, src, *vf), encode(enc, src, *vf, "--no-mbtree")
        switch(on, off, "veryfast")
        check(encode(enc, src, "--no-mbtree", *vf, "--mbtree")[0] == on[0], "the last flag wins (--mbtree)")
        check(encode(enc, src, "--mbtree", *vf, "--no-mbtree")[0] == off[0], "the last flag wins (--no-mbtree)")
        la0 = (*vf, "--rc-lookahead", "0")
        switch(encode(enc, src, *la0), encode(enc, src, *la0, "--no-mbtree"), "B frames without a window")
        check(encode(enc, src, "--qp", "30")[1] == 0, "constant QP's SEI says mbtree=0")

        src, stats = os.path.join(d, "grain.y4m"), os.path.join(d, "s.json")
        grain(src, [4] * 6 + [90] * 40)
        opening = []
        for threads in "1", "8", "8", "8":
            encode(enc, src, "--preset", "superfast", "--no-mbtree", "--rc-lookahead", "20",
                   "--bitrate", "500", "--threads", threads, "--frame-stats", stats)
            opening.append(json.loads(open(stats).readline())["qp"])
        check(len(set(opening)) == 1, f"the opening QP at 1 thread, then 3 times at 8: {opening}")

    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
