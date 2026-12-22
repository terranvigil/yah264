#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""preset_check.py - what the fast presets turn off, and what they must not lose.

    python3 tests/preset_check.py path/to/cli/y264

On synthetic clips, no corpus and no ffmpeg needed:

- the last of --mbtree and --no-mbtree wins, and the settings SEI reports
  whether mb-tree ran;
- superfast runs without mb-tree until --mbtree;
- one-pass ABR on an expensive noise opening before cheap content comes off
  the opening QP during the noise, and spends its rate after it;
- ultrafast runs the per-frame ABR model, the one --abr-model reaches, and
  superfast the rate-factor ledger;
- --rd-surv-rank moves subme 7 and not subme 6;
- with no mb-tree, ABR opens at 8 threads on the QP it opens on at 1;
- a P's --nal-hrd QP floor lasts to the next P at superfast, or each P is
  coded again and again;
- veryfast runs no RDOQ until --trellis 1, and says so to --psy-trellis.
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


def write(path, lumas):
    chroma = bytes([128]) * (W * H // 2)
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for y in lumas:
            f.write(b"FRAME\n" + y + chroma)


def pan(rows, step, n):
    return [b"".join(r[step * k:step * k + W] for r in rows) for k in range(n)]


def cpu(enc, src, *args):
    """user seconds of a one-thread encode, the best of 3"""
    best = float("inf")
    for _ in range(3):
        t0 = os.times().children_user
        encode(enc, src, *args)
        best = min(best, os.times().children_user - t0)
    return best


def encode(enc, src, *args):
    r = subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", *args, "-o", "-"],
                       capture_output=True, check=True)
    m = re.search(rb"mbtree=(\d)", r.stdout)
    return r.stdout, int(m[1]) if m else None


def no_rdoq(enc, d, check):
    src = os.path.join(d, "t0.y4m")
    vf = ("--preset", "veryfast")

    rng = random.Random(1)
    texture = []
    for _ in range(H):
        v, r = 128, bytearray()
        for _ in range(W + 48):
            v = max(20, min(235, v + rng.randrange(-24, 25)))
            r.append(v)
        texture.append(bytes(r))
    write(src, pan(texture, 2, 24))
    plain, rdoq = encode(enc, src, *vf)[0], encode(enc, src, *vf, "--trellis", "1")[0]
    check(plain != rdoq, "--trellis 1 changes veryfast")
    check(encode(enc, src, "--trellis", "1", *vf)[0] == rdoq, "--trellis 1 before --preset does too")
    for trellis, warns in ("0", True), ("1", False):
        err = subprocess.run([*WRAP, enc, "--input-y4m", src, *vf, "--trellis", trellis, "--psy-trellis", "1",
                              "--frames", "2", "-o", "-"], capture_output=True, check=True).stderr
        check((b"--psy-trellis has no effect" in err) == warns, f"--psy-trellis at --trellis {trellis}: warning {warns}")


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

        sf = ("--preset", "superfast", "--crf", "26")
        switch(encode(enc, src, *sf, "--mbtree"), encode(enc, src, *sf), "superfast")

        src, stats = os.path.join(d, "noise.y4m"), os.path.join(d, "s.json")
        clip(src, 75, 200)
        rate = 1000
        for window in "1", "2":      # both too short for the lowres opening fit
            encode(enc, src, "--preset", "superfast", "--rc-lookahead", window, "--bitrate", str(rate),
                   "--frame-stats", stats)
            by = {r["frame"]: r["bytes"] for r in map(json.loads, open(stats))}
            kbps = lambda a, z: sum(by[k] for k in range(a, z)) * 8 * 25 / (z - a) / 1000
            noise, last = kbps(0, 75), kbps(175, 275)
            print(f"     window {window}, {rate} kbit/s asked: {noise:.0f} in the noise, {last:.0f} in the last 4 s")
            check(noise < 2 * rate, f"window {window}: the noise opening is paid down")
            check(last > 0.5 * rate, f"window {window}: the content after it gets its rate back")

        src = os.path.join(d, "pan.y4m")
        for preset, moves in ("ultrafast", True), ("superfast", False):
            abr = ("--preset", preset, "--bitrate", "300")
            same = encode(enc, src, *abr)[0] == encode(enc, src, *abr, "--abr-model", "rf")[0]
            check(same != moves, f"--abr-model rf {'moves' if moves else 'leaves'} {preset}")

        src = os.path.join(d, "grain.y4m")
        grain(src, [16] * 24)
        for subme, moves in ("6", False), ("7", True):
            sm = ("--crf", "26", "--subme", subme)
            same = encode(enc, src, *sm)[0] == encode(enc, src, *sm, "--rd-surv-rank", "1")[0]
            check(same != moves, f"--rd-surv-rank 1 {'moves' if moves else 'leaves'} --subme {subme}")

        no_rdoq(enc, d, check)

        src = os.path.join(d, "grain.y4m")
        grain(src, [4] * 6 + [90] * 40)
        opening = []
        for threads in "1", "8", "8", "8":
            encode(enc, src, "--preset", "superfast", "--no-mbtree", "--rc-lookahead", "20",
                   "--bitrate", "500", "--threads", threads, "--frame-stats", stats)
            opening.append(json.loads(open(stats).readline())["qp"])
        check(len(set(opening)) == 1, f"the opening QP at 1 thread, then 3 times at 8: {opening}")

        grain(src, [64] * 100)
        for window in "1", "3":      # both end before the next P
            sf = ("--preset", "superfast", "--rc-lookahead", window, "--b-adapt", "0")
            hrd = cpu(enc, src, *sf, "--bitrate", "200", "--vbv-maxrate", "200", "--vbv-bufsize", "25",
                      "--nal-hrd", "cbr")
            plain = cpu(enc, src, *sf, "--qp", "40")
            check(hrd < 2.2 * plain, f"window {window}: --nal-hrd takes {hrd / plain:.2f}x the CPU of --qp 40")
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
