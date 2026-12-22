#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""preset_check.py - what the fast presets turn off, and what they must not lose.

    python3 tests/preset_check.py path/to/cli/y264 [--dev-knobs]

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
- veryfast runs no RDOQ until --trellis 1, and says so to --psy-trellis;
- without RDOQ text at the top QPs takes at most a fifth more bits, P intra is
  tried up to 9/8 of the inter SATD at 1080p and no skip smears scrolling text, faint
  or not, or freezes faint texture;
- without RDOQ no skip blurs a B frame of a swinging texture, with or without
  repeated frames;
- without RDOQ the skip probe drops what the coder decimates, up to a limit on
  the energy and on the mean of each 8x8, and on each 4x4's energy in text and
  graphics;
- the lookahead at --subme 4 and below keeps the B frames of a wide or dim pan,
  tracks fine texture and reads fewer quarter-pel blocks;
- the skip screen changes nothing (--dev-knobs, a build that reads Y264_*).
"""
import json, math, os, random, re, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H = 352, 288
TEXT_DROP = 2.0     # dB the worst frame of scrolling text may fall under the median one
BLUR_DROP = 1.0     # dB the worst non-reference B frame may lose to the strict skip probe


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


def write(path, lumas, w=W):
    chroma = bytes([128]) * (w * H // 2)
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (w, H))
        for y in lumas:
            f.write(b"FRAME\n" + y + chroma)


def lumas(path):
    d = open(path, "rb").read()
    i, out = d.index(b"\n") + 1, []
    while i < len(d):
        i = d.index(b"\n", i) + 1
        out.append(d[i:i + W * H])
        i += W * H * 3 // 2
    return out


def picture(luma):
    """one luma plane from a function of x and y"""
    return bytes(luma(x, y) for y in range(H) for x in range(W))


def cells(rows):
    """every sample of rows as a 2x2 cell"""
    return [bytes(v for v in rows[y // 2] for _ in "xx") for y in range(2 * len(rows))]


def blobs(seed, w, cell, amp):
    """smooth random shapes of +-amp around 90"""
    rng = random.Random(seed)
    g = [[rng.uniform(-amp, amp) for _ in range(w // cell + 2)] for _ in range(H // cell + 2)]
    rows = []
    for y in range(H):
        t = y % cell / cell
        r = [a + (b - a) * t for a, b in zip(g[y // cell], g[y // cell + 1])]
        rows.append(bytes(int(90.5 + r[x // cell] + (r[x // cell + 1] - r[x // cell]) * (x % cell) / cell)
                          for x in range(w)))
    return rows


def pan(rows, step, n):
    return [b"".join(r[step * k:step * k + W] for r in rows) for k in range(n)]


GLYPHS = ("0E11111F111111 1E11111E11111E 0E11101010110E 1F10101E10101F 1111111F111111 "
          "0E04040404040E 1010101010101F 0E11111111110E 1F040404040404 11191515131111")


def text(fg, bg, n):
    """n frames of soft 5x7 text at twice its size, scrolling up 2 px a frame"""
    rng = random.Random(3)
    font = [bytes.fromhex(g) for g in GLYPHS.split()]
    page = [[bg] * W for _ in range(H + 2 * n + 20)]
    for y0 in range(4, len(page) - 14, 20):
        for x0 in range(8, W - 10, 12):
            if rng.random() < .18:
                continue
            g = rng.choice(font)
            for y in range(14):
                for x in range(10):
                    if g[y // 2] >> (4 - x // 2) & 1:
                        page[y0 + y][x0 + x] = fg
    page = [bytes((2 * r[x] + r[x - 1] + r[(x + 1) % W]) >> 2 for x in range(W)) for r in page]
    return [b"".join(page[2 * k:2 * k + H]) for k in range(n)]


def psnr(a, b):
    sq = [v * v for v in range(256)]
    return 10 * math.log10(255 * 255 * W * H / max(1, sum(sq[abs(x - y)] for x, y in zip(a, b))))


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


def no_rdoq(enc, d, check, dev_knobs):
    src, rec, stats = (os.path.join(d, n) for n in ("t0.y4m", "rec.y4m", "t0.json"))
    vf = ("--preset", "veryfast")

    def frames(*args):
        encode(enc, src, *args, "--frame-stats", stats)
        return sorted(map(json.loads, open(stats)), key=lambda r: r["frame"])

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

    # at the top QPs the trial rate is most of what keeps a macroblock skipped
    write(src, text(90, 32, 80))
    for qp in "48", "51":
        plain, rdoq = (len(encode(enc, src, *vf, "--qp", qp, "--trellis", t)[0]) for t in "01")
        check(plain < 1.2 * rdoq, f"faint scrolling text at --qp {qp}: {plain} bytes, {rdoq} with RDOQ")

    # one macroblock tiled: diagonal stripes that 8x8 intra predicts, over a
    # reference whose noise puts inter's SATD just above or below 8/9 of intra's
    rng = random.Random(7)
    noise = [rng.random() * 2 - 1 for _ in range(256)]
    stripe = [[135 - abs((x + y) % 16 * 11.25 - 90) for x in range(16)] for y in range(16)]
    size = {}
    for wide, amp in (1920, 41), (1920, 42), (352, 41), (352, 42):
        noisy, clean = (b"".join(bytes(max(0, min(255, int(stripe[y][x] + a * noise[y * 16 + x]))) for x in range(16))
                                 * (wide // 16) for y in range(16)) * (H // 16) for a in (amp, 0))
        write(src, [noisy, clean], wide)
        size[wide, amp] = frames(*vf, "--bframes", "0", "--no-scenecut", "--qp", "30")[1]["bytes"]
    check(2 * size[1920, 42] < size[1920, 41], f"P intra is tried up to 9/8 of the inter SATD at 1920 wide: {size}")
    check(2 * size[352, 42] > size[352, 41], f"but not at 352 wide, where no I_8x8 trial follows: {size}")

    # pans the lookahead must still follow
    rows = cells([bytes(100 + rng.randrange(24) for _ in range((W + 32 * 12) // 2)) for _ in range(H // 2)])
    write(src, pan(rows, 32, 12))
    for subme in "4", "5":
        types = "".join(r["type"] for r in frames("--subme", subme, "--crf", "26"))
        check("B" in types, f"a 32-pixel pan at --subme {subme}: {types}")
    for codes, crf in (8, "34"), (2, "23"):
        write(src, pan(blobs(4, W + 8 * 24, 16, codes), 8, 24))
        for preset in "veryfast", "faster":
            types = "".join(r["type"] for r in frames("--preset", preset, "--crf", crf))
            check(types.count("B") > 12, f"a pan of +-{codes} codes at {preset}: {types}")
    fine = random.Random(5)
    rows = cells([bytes(100 + fine.randrange(12) for _ in range((W + 8 * 24) // 2)) for _ in range(H // 2)])
    write(src, pan(rows, 8, 24))
    for adapt in "1", "0":
        short, full = (len(encode(enc, src, *vf, "--crf", "20", "--b-adapt", adapt, "--subme", s)[0]) for s in "25")
        check(short < 1.1 * full, f"a fine-texture pan, --b-adapt {adapt}: {short} bytes at --subme 2, {full} at 5")

    for fg, crf in (200, "36"), (120, "40"), (56, "32"):
        page = text(fg, 32, 40)
        write(src, page)
        encode(enc, src, *vf, "--crf", crf, "--dump-recon", rec)
        db = sorted(map(psnr, page, lumas(rec)))
        check(db[0] > db[20] - TEXT_DROP, f"scrolling text, {fg - 32} codes, at --crf {crf}: worst frame {db[0]:.1f} dB, median {db[20]:.1f}")

    # a texture swinging sideways, each frame shown once or twice: skips
    # may not blur a B frame far below what the strict probe leaves
    page = [bytes(a + b - 90 for a, b in zip(*r)) for r in zip(blobs(4, W + 120, 16, 24), blobs(9, W + 120, 3, 24))]
    swing = [b"".join(r[x:x + W] for r in page) for x in (int(60 + 40 * math.sin(k / 5)) for k in range(24))]
    for what, clip in ("once", swing), ("twice", [f for f in swing[:12] for _ in "xx"]):
        write(src, clip)
        for crf in "32", "36":
            worst = []
            for trellis in "0", "1":
                encode(enc, src, *vf, "--crf", crf, "--trellis", trellis, "--dump-recon", rec, "--frame-stats", stats)
                out = lumas(rec)
                worst.append(min(psnr(clip[f["frame"]], out[f["frame"]]) for f in map(json.loads, open(stats))
                                 if f["type"] in "Bb" and not f["ref"]))
            check(worst[0] > worst[1] - BLUR_DROP, f"a swinging texture, each frame {what}, at --crf {crf}: "
                  f"worst B {worst[0]:.1f} dB, {worst[1]:.1f} with RDOQ")

    # faint texture (12 codes) panning 2 pixels a frame, under every deadzone
    write(src, pan(cells([bytes(100 + rng.randrange(12) for _ in range(W // 2 + 4)) for _ in range(H // 2)]), 2, 4))
    encode(enc, src, *vf, "--bframes", "0", "--no-scenecut", "--qp", "30", "--dump-recon", rec)
    out = lumas(rec)
    still = sum(a[y * W + x:y * W + x + 16] == b[y * W + x:y * W + x + 16]
                for a, b in zip(out, out[1:]) for y in range(8, H, 16) for x in range(0, W, 16))
    check(still < 40, f"faint moving texture: {still} of 1188 macroblocks stand still")

    # frames 0 and 1 differ by just more or just less than one rule of the
    # probe allows. A skip leaves frame 1 standing still; a searched one moves.
    phase = [rng.randrange(4) for _ in range(H // 2)]
    wave = (1, -1, -1, 1)
    bars = lambda amp, dx: picture(lambda x, y: 100 + amp * ((x // 2 + dx + phase[y // 2]) % 4 > 1))
    drawn = lambda dx: picture(lambda x, y: 100 + 24 * (y // 8 & 1) + (6 if y % 8 < 4 else 2)
                               * ((x // 2 + dx + phase[y // 2]) % 4 > 1))
    ripple = lambda dy: picture(lambda x, y: 100 + 3 * wave[x % 4] * wave[(y + dy) % 4] * (x % 8 < 4))
    flat, tiles = picture(lambda x, y: 100), picture(lambda x, y: 105 if x // 8 + y // 8 & 1 else 95)
    for what, kind, qp, first, second, skips in (
            ("1.8 squared steps in each 8x8 of a reference", "P", 32, bars(6, 0), bars(6, 1), False),
            ("2.5 squared steps in each 8x8 of a B frame", "B", 32, bars(7, 0), bars(7, 1), False),
            ("1.6 squared steps in one at a coarse QP", "B", 36, bars(9, 0), bars(9, 1), False),
            ("1.1 squared steps in a reference at a coarser one", "P", 40, bars(12, 0), bars(12, 1), False),
            ("0.45 squared steps in half the 4x4 blocks of a drawn macroblock", "P", 32, drawn(0), drawn(1), False),
            ("one level the coder decimates in half the 4x4 blocks", "P", 33, ripple(0), ripple(2), True),
            ("8x8 blocks 5 codes off", "P", 36, flat, tiles, False)):
        write(src, [first, second, first])
        with open(os.path.join(d, "qp"), "w") as f:
            f.write(f"0 I 10\n1 {kind} {qp}\n2 P 10\n")
        encode(enc, src, *vf, "--bframes", "1", "--b-adapt", "0", "--no-scenecut", "--qpfile", f.name,
               "--dump-recon", rec)
        a, b, _ = lumas(rec)
        still = sum(a[y * W + x:y * W + x + 16] == b[y * W + x:y * W + x + 16]
                    for y in range(8, H, 16) for x in range(0, W, 16))
        check(still > 390 if skips else still < 40, f"{what}: {still} of 396 macroblocks stand still")

    if dev_knobs:
        write(src, pan(blobs(4, W + 6 * 24, 12, 20), 6, 24))
        reads = []
        for subme in "4", "5":
            err = subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", "--subme", subme, "--no-mbtree",
                                  "-o", "-"], env=dict(os.environ, Y264_LRSUB_CENSUS="1"), capture_output=True, check=True)
            reads.append(int(re.search(rb"reads (\d+)", err.stderr)[1]))
        check(2 * reads[0] < reads[1], f"quarter-pel lowres blocks read at --subme 4 and 5: {reads}")

        a, b = pan(texture, 4, 12), pan(texture[::-1], 2, 12)
        write(src, [bytes((p * (12 - k) + q * k) // 12 for p, q in zip(a[k], b[k])) for k in range(12)]
              + text(120, 32, 12))
        for crf in "28", "34":
            runs = {m: subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", *vf, "--crf", crf, "-o", "-"],
                                      env=dict(os.environ, Y264_BSKIP_SCREEN=m), capture_output=True, check=True)
                    for m in "012"}
            check(runs["0"].stdout == runs["1"].stdout == runs["2"].stdout, f"the skip screen changes nothing at --crf {crf}")
            check(b"BSKIP_SCREEN: probes=" in runs["2"].stderr, "and its cross-check ran")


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

        no_rdoq(enc, d, check, "--dev-knobs" in sys.argv)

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
