#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""preset_check.py - what the fast presets turn off, and what they must not lose.

    python3 tests/preset_check.py path/to/cli/y264 [--dev-knobs]

On synthetic clips, no corpus and no ffmpeg needed:

- the last of --mbtree and --no-mbtree wins, and the settings SEI reports
  whether mb-tree ran;
- superfast runs without mb-tree until --mbtree;
- a fast scroll, up or sideways, costs at most half again as much with B frames
  as without;
- up or down, it costs about the same on 8 threads as on 1, also in a narrow strip
  and just before a key frame, and at slow summed over colors and CRFs;
- a faint picture that changes every second frame keeps its B frames;
- 7 B frames cost about what 3 do on text scrolling up, down or back and forth;
- with one reference --direct auto finds the better mode at a coarse QP;
- a starved B frame of faint scrolling text takes no skip with a wrong vector;
- the last B run of a stream costs about what the one before it does;
- beside a still page B frames cost less than none, across cuts weights cost
  nothing, and on a pan's flashes, darker or clipped, they save a fifth;
- with open GOPs it costs less than with closed ones;
- at --threads 1 every run writes the same file, with --gop-threads too;
- one-pass ABR on an expensive noise opening before cheap content comes off
  the opening QP during the noise, and spends its rate after it;
- one-pass CBR gives a still, faintly noisy opening no large share of its
  buffer, capped VBR codes the cut behind it at a sane QP, also with the buffer
  low, ABR no finer than it opened, and the P after the cut isn't starved;
- ABR on 8 threads doesn't starve the picture after a black stretch;
- ultrafast runs the per-frame ABR model, the one --abr-model reaches, and
  superfast the rate-factor ledger;
- --rd-surv-rank moves subme 7 and not subme 6;
- with no mb-tree, ABR opens at 8 threads on the QP it opens on at 1;
- a P's --nal-hrd QP floor lasts to the next P at superfast, or each P is
  coded again and again;
- veryfast runs no RDOQ until --trellis 1, and says so to --psy-trellis;
- without RDOQ text at the top QPs takes at most a quarter more bits, P intra is
  tried up to 9/8 of the inter SATD and no skip smears scrolling text, faint
  or not, or freezes faint texture;
- without RDOQ no skip blurs a B frame of a swinging texture, with or without
  repeated frames;
- without RDOQ the skip probe drops what the coder decimates, up to a limit on
  the energy and on the mean of each 8x8, and on each 4x4's energy in text and
  graphics;
- the lookahead at --subme 4 and below keeps the B frames of a wide or dim pan,
  tracks fine texture and reads fewer sub-pel blocks than --subme 5, where the
  B frames and mb-tree read no quarter-pel ones;
- subme 1 ignores --psy-rd, runs --direct auto as spatial, codes the same
  stream in C and in every SIMD tier, in 8 and 10 bits, whether or not the
  reconstruction is read and whatever the heap held, and refuses another
  subme's saved scan;
- subme 1 keeps sharp scrolling text as clean as the 4x4 transform does and
  flat areas uncovered in a B frame clean, spends bits on faint text at the top
  QPs like veryfast, codes P intra under 14/16 of the inter SATD and still
  follows pans, fine texture and tiles that part;
- the skip and chroma screens change nothing (--dev-knobs, a build that reads
  Y264_*).
"""
import json, math, os, random, re, resource, shlex, subprocess, sys, tempfile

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


def write(path, lumas, depth=8, chroma=None):
    widen = lambda p: p if depth == 8 else b"".join(v.to_bytes(2, "little") for v in (x << depth - 8 for x in p))
    grey = widen(bytes([128]) * (W * H // 2))
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 %s\n" % (W, H, b"C420jpeg" if depth == 8 else b"C420p10"))
        for k, y in enumerate(lumas):
            f.write(b"FRAME\n" + widen(y) + (widen(chroma[k]) if chroma else grey))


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


def text(fg, bg, n, soft=True, step=2):
    """n frames of 5x7 text at twice its size, scrolling up step px a frame"""
    rng = random.Random(3)
    font = [bytes.fromhex(g) for g in GLYPHS.split()]
    page = [[bg] * W for _ in range(H + step * n + 20)]
    for y0 in range(4, len(page) - 14, 20):
        for x0 in range(8, W - 10, 12):
            if rng.random() < .18:
                continue
            g = rng.choice(font)
            for y in range(14):
                for x in range(10):
                    if g[y // 2] >> (4 - x // 2) & 1:
                        page[y0 + y][x0 + x] = fg
    if not soft:
        return [b"".join(map(bytes, page[step * k:step * k + H])) for k in range(n)]
    page = [bytes((2 * r[x] + r[x - 1] + r[(x + 1) % W]) >> 2 for x in range(W)) for r in page]
    return [b"".join(page[step * k:step * k + H]) for k in range(n)]


def psnr(a, b):
    sq = [v * v for v in range(256)]
    return 10 * math.log10(255 * 255 * W * H / max(1, sum(sq[abs(x - y)] for x, y in zip(a, b))))


def cpu(enc, src, *runs):
    """CPU seconds of one-thread encodes, the best of 3 each, in turns: a test on the same core then slows them all"""
    def spent():
        r = resource.getrusage(resource.RUSAGE_CHILDREN)
        return r.ru_utime + r.ru_stime
    best = [float("inf")] * len(runs)
    for _ in range(3):
        for i, args in enumerate(runs):
            t0 = spent()
            encode(enc, src, *args)
            best[i] = min(best[i], spent() - t0)
    return best


def encode(enc, src, *args, env=None):
    r = subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", *args, "-o", "-"],
                       capture_output=True, check=True, env=dict(os.environ, **env or {}))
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
        check(plain < 1.25 * rdoq, f"faint scrolling text at --qp {qp}: {plain} bytes, {rdoq} with RDOQ")

    # one macroblock tiled: diagonal stripes that 8x8 intra predicts, over a
    # reference whose noise puts inter's SATD just above or below 8/9 of intra's
    rng = random.Random(7)
    noise = [rng.random() * 2 - 1 for _ in range(256)]
    stripe = [[135 - abs((x + y) % 16 * 11.25 - 90) for x in range(16)] for y in range(16)]
    size = []
    for amp in 41, 42:
        noisy, clean = ([bytes(max(0, min(255, int(stripe[y][x] + a * noise[y * 16 + x]))) for x in range(16)) * (W // 16)
                         for y in range(16)] for a in (amp, 0))
        write(src, [b"".join(noisy) * (H // 16), b"".join(clean) * (H // 16)])
        size.append(frames(*vf, "--bframes", "0", "--no-scenecut", "--qp", "30")[1]["bytes"])
    check(2 * size[1] < size[0], f"P intra is tried up to 9/8 of the inter SATD: {size[0]}, then {size[1]} bytes")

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
        write(src, pan(blobs(4, W + 3 * 24, 12, 20), 3, 24))
        reads, quarter = [], []
        for opts in ("4", "--no-mbtree"), ("5",):
            err = subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", "--crf", "23", "--b-adapt", "0",
                                  "--subme", *opts, "-o", "-"],
                                 env=dict(os.environ, Y264_LRSUB_CENSUS="1"), capture_output=True, check=True).stderr
            by = {(int(y), int(x)): int(n) for y, x, n in re.findall(rb"\(fy(\d) fx(\d)\) +(\d+) reads", err)}
            reads.append(sum(by.values()))
            quarter.append(sum(n for (y, x), n in by.items() if y & 1 or x & 1))
        check(0 < quarter[0] == quarter[1], f"quarter-pel lowres blocks read at --subme 4 without mb-tree and at 5: {quarter}")
        check(reads[0] < reads[1] < 2 * reads[0], f"sub-pel lowres blocks read at --subme 4 without mb-tree and at 5: {reads}")

        a, b = pan(texture, 4, 12), pan(texture[::-1], 2, 12)
        write(src, [bytes((p * (12 - k) + q * k) // 12 for p, q in zip(a[k], b[k])) for k in range(12)]
              + text(120, 32, 12))
        for crf in "28", "34":
            runs = {m: subprocess.run([*WRAP, enc, "--input-y4m", src, "--threads", "1", *vf, "--crf", crf, "-o", "-"],
                                      env=dict(os.environ, Y264_BSKIP_SCREEN=m), capture_output=True, check=True)
                    for m in "012"}
            check(runs["0"].stdout == runs["1"].stdout == runs["2"].stdout, f"the skip screens change nothing at --crf {crf}")
            check(b"BSKIP_SCREEN: probes=" in runs["2"].stderr, "and its cross-check ran")


def subme1(enc, d, check, dev_knobs):
    src, rec, stats = (os.path.join(d, n) for n in ("s1.y4m", "rec.y4m", "s1.json"))
    sf, vf = ("--preset", "superfast"), ("--preset", "veryfast")

    def frames(*args):
        out = encode(enc, src, *args, "--frame-stats", stats, "--dump-recon", rec)[0]
        return sorted(map(json.loads, open(stats)), key=lambda r: r["frame"]), lumas(rec), len(out)

    # the options it settles
    page = [bytes(a + b - 90 for a, b in zip(*r)) for r in zip(blobs(4, W + 120, 16, 24), blobs(9, W + 120, 3, 24))]
    swing = [b"".join(r[x:x + W] for r in page) for x in (int(60 + 40 * math.sin(k / 5)) for k in range(24))]
    write(src, swing)
    out = lambda *args: encode(enc, src, *args)[0]
    psy = lambda *args: re.sub(rb"psy[-_a-z]*=[\d.:]+", b"", out(*args))
    for args, same in (sf, True), (vf, False):
        check((psy(*args, "--psy-rd", "1") == psy(*args, "--psy-rd", "2")) == same, f"--psy-rd at {args[1]}: ignored {same}")
    check(out(*sf) == out(*sf, "--dump-recon", rec), "the stream doesn't depend on a reader of the reconstruction")
    direct = lambda mode: re.sub(rb"direct=\w+", b"", out(*sf, "--direct", mode))
    check(direct("auto") == direct("spatial") != direct("temporal"), "--direct auto at superfast is spatial")

    # one stream from C and every tier; a tier this machine lacks runs the next one down
    for depth in 8, 10:
        write(src, swing[:12] + text(200, 32, 6), depth)
        for preset in "superfast", "ultrafast":
            args = "--preset", preset, "--bframes", "3"
            want = out(*args, "--no-asm")
            check(want == out(*args), f"{preset}, {depth}-bit: C and SIMD code the same stream")
            for tier in ("none", "sse4", "avx2", "neon") if dev_knobs else ():
                check(want == encode(enc, src, *args, env={"Y264_SIMD_FORCE": tier})[0], f"{preset}, {depth}-bit: and {tier}")
    if dev_knobs:
        # chroma that differs from its prediction by a level or so
        tint = [bytes(118 + (v * (7 + k % 3) >> 5) for v in f[:W * H // 2]) for k, f in enumerate(swing)]
        write(src, swing[:12] + text(120, 32, 12), chroma=tint)
        for crf in "24", "34":
            runs = [encode(enc, src, *sf, "--crf", crf, env={"Y264_BSKIP_SCREEN": m})[0] for m in "012"]
            check(runs[0] == runs[1] == runs[2], f"nor do they at superfast, --crf {crf}")

    # a brighter frame of other content, the fade test's worst match, over
    # whatever the heap held (glibc fills it with MALLOC_PERTURB_)
    lit = bytes(min(255, 16 + (v - 16) * 3 // 2) if v > 16 else v for v in range(256))
    clip = pan(blobs(4, W + 80, 16, 60), 2, 14)
    clip[5] = pan(blobs(9, W + 80, 5, 60), 3, 6)[5].translate(lit)
    write(src, clip)
    for preset in "superfast", "ultrafast":
        a, b = (encode(enc, src, "--preset", preset, "--weightp", "1", "--crf", "26", "--bframes", "0", env={"MALLOC_PERTURB_": v})[0]
                for v in ("85", "170"))
        check(a == b, f"a flash at {preset} doesn't depend on the heap")

    # a saved scan names the blocks it read
    scan = os.path.join(d, "s1.scan")
    write(src, swing)
    cut = "--cut-split", "--threads", "2"
    encode(enc, src, "--preset", "medium", *cut, "--scan-out", scan)
    r = subprocess.run([*WRAP, enc, "--input-y4m", src, *sf, *cut, "--scan-in", scan, "-o", os.devnull], capture_output=True)
    check(r.returncode != 0 and b"--scan-in" in r.stderr, "superfast refuses medium's scan")
    check(out(*sf, *cut, "--scan-out", scan) == out(*sf, *cut, "--scan-in", scan), "and takes its own")
    # nor a field coded encode a progressive scan: fields vote no pan
    r = subprocess.run([*WRAP, enc, "--input-y4m", src, *sf, *cut, "--tff", "--scan-in", scan, "-o", os.devnull], capture_output=True)
    check(r.returncode != 0 and b"--scan-in" in r.stderr, "--tff refuses a progressive scan")

    # ringing round sharp glyphs: bytes times error, against the 4x4 transform alone
    for fg, bg in (20, 235), (210, 32):
        clip = text(fg, bg, 24, soft=False)
        write(src, clip)
        for crf in "23", "28":
            cost = [size * sum(10 ** (-psnr(x, y) / 10) for x, y in zip(clip, o)) / len(clip) * 255 ** 2
                    for _, o, size in (frames(*sf, "--crf", crf, *a) for a in ((), ("--no-transform-8x8",)))]
            check(cost[0] < 1.25 * cost[1], f"sharp text, {fg} on {bg}, at --crf {crf}: bytes times MSE "
                  f"{cost[0]:.0f}, {cost[1]:.0f} without the 8x8 transform")

    # 32x32 tiles that turn flat or textured at random: a B frame's flat ones are in neither reference
    sq = [(v - 225) ** 2 for v in range(256)]
    for mid, amp, qp, mean, over in (60, 40, "30", .2, 8), (60, 40, "34", .2, 8), (180, 40, "30", .15, 1), (225, 24, "34", 4.8, 50):
        err = []
        for seed in range(2, 6):
            rng = random.Random(seed)
            maps = [[[rng.random() < .5 for _ in range(W // 32)] for _ in range(H // 32)] for _ in range(16)]
            tex = [bytes(min(255, rng.randrange(mid - amp, mid + amp + 1)) for _ in range(W + 64)) for _ in range(H)]
            write(src, [b"".join(bytes([225]) * 32 if m[y // 32][x] else tex[y][32 * x + 3 * k % 60:][:32]
                                 for y in range(H) for x in range(W // 32)) for k, m in enumerate(maps)])
            recs, o, _ = frames(*sf, "--b-adapt", "0", "--no-scenecut", "--qp", qp)
            err += [sum(sq[v] for y in range(32 * r, 32 * r + 32) for v in o[f["frame"]][y * W + 32 * x:y * W + 32 * x + 32]) / 1024
                    for f in recs if f["type"] in "Bb" for r in range(H // 32) for x in range(W // 32) if maps[f["frame"]][r][x]]
        check(sum(err) < mean * len(err) and sum(e > 15 for e in err) < over, f"flat tiles by {mid} +-{amp}, B frames at --qp {qp}: "
              f"MSE {sum(err) / len(err):.2f}, worst {max(err):.0f}, {sum(e > 15 for e in err)} of {len(err)} over 15")

    # a coded macroblock per refused skip may not swell the top QPs
    write(src, text(90, 32, 60))
    for qp in "44", "51":
        one, two = (len(out(*a, "--qp", qp)) for a in (sf, vf))
        check(one < 1.2 * two, f"faint scrolling text at --qp {qp}: {one} bytes, {two} at veryfast")

    # P intra once SATD puts it under 14/16 of inter, and not before
    rng = random.Random(7)
    noise = [rng.random() * 2 - 1 for _ in range(256)]
    stripe = [[135 - abs((x + y) % 16 * 11.25 - 90) for x in range(16)] for y in range(16)]
    size = []
    for amp in 47, 50:
        noisy, clean = ([bytes(max(0, min(255, int(stripe[y][x] + a * noise[y * 16 + x]))) for x in range(16)) * (W // 16)
                         for y in range(16)] for a in (amp, 0))
        write(src, [b"".join(noisy) * (H // 16), b"".join(clean) * (H // 16)])
        size.append(frames(*sf, "--bframes", "0", "--no-scenecut", "--qp", "30")[0][1]["bytes"])
    check(2 * size[1] < size[0], f"P intra goes ahead under 14/16 of the inter SATD: {size[0]}, then {size[1]} bytes")

    # a picture in neither reference still codes well without B intra
    still, other = picture(lambda x, y: 60 + (x * 3 + y * 5) % 97), picture(lambda x, y: 200 - (x * 7 ^ y * 3) % 89)
    write(src, [still, other, still, still])
    db = [psnr(other, frames(*sf, "--b-adapt", "0", "--no-scenecut", "--qp", "30", *a)[1][1]) for a in ((), ("--subme", "2"))]
    check(db[0] > db[1] - 1, f"a B frame like neither reference: {db[0]:.1f} dB, {db[1]:.1f} at --subme 2")

    # motion the short search and the sparse fields must still find
    rows = cells([bytes(100 + rng.randrange(24) for _ in range((W + 32 * 12) // 2)) for _ in range(H // 2)])
    fine = cells([bytes(100 + rng.randrange(12) for _ in range((W + 8 * 24) // 2)) for _ in range(H // 2)])
    slow = blobs(4, W + 8 * 24, 16, 8)
    grit = blobs(6, W + 40, 3, 40)
    half = [bytes((a + b + 1) >> 1 for a, b in zip(r, r[1:])) for r in grit]
    bed = blobs(8, W + 16, 6, 60)      # 32x32 tiles, each on its own way
    walk = [[8 + 4 * ((k ^ t) & 1) - 2 * (t % 3) for t in range(99)] for k in range(12)]
    shake = [b"".join(bed[y][x + d[y // 32 * 11 + x // 32]:][:32] for y in range(H) for x in range(0, W, 32)) for d in walk]
    odd = [b"".join(r[3 * k // 2:3 * k // 2 + W] for r in (half if k & 1 else grit)) for k in range(12)]
    for what, clip, crf, over in (("a 32-pixel pan", pan(rows, 32, 12), "26", 1.15), ("fine texture", pan(fine, 8, 24), "20", 1.25),
                                  ("a faint pan", pan(slow, 8, 24), "34", 1.15), ("a swing", swing, "28", 1.15),
                                  ("tiles that shake apart, no lookahead", shake, "28", 1.15), ("1.5 pixels a frame", odd, "28", 1.15)):
        write(src, clip)
        ponly = ("--bframes", "0", "--rc-lookahead", "0") if clip in (shake, odd) else ()
        a, b = (frames(*sf, "--crf", crf, "--subme", s, *ponly) for s in "12")
        types = ["".join(r["type"] for r in f[0]) for f in (a, b)]
        check(2 * types[0].count("B") >= types[1].count("B"), f"{what}: {types[0]}, {types[1]} at --subme 2")
        qa, qb = (sum(map(psnr, clip, f[1])) / len(clip) for f in (a, b))
        check(a[2] < over * b[2] * 2 ** ((qa - qb) / 6), f"{what}: {a[2]} bytes at {qa:.1f} dB, {b[2]} at {qb:.1f} at --subme 2")

    # the faults a loose skip leaves
    for fg, crf in (200, "36"), (120, "40"), (56, "32"):
        clip = text(fg, 32, 40)
        write(src, clip)
        db = sorted(map(psnr, clip, frames(*sf, "--crf", crf)[1]))
        check(db[0] > db[20] - TEXT_DROP, f"scrolling text, {fg - 32} codes, at --crf {crf}: worst frame {db[0]:.1f} dB, median {db[20]:.1f}")
    for what, clip in ("once", swing), ("twice", [f for f in swing[:12] for _ in "xx"]):
        write(src, clip)
        for crf in "32", "36":
            worst = [min(psnr(clip[f["frame"]], o[f["frame"]]) for f in fr if f["type"] in "Bb" and not f["ref"])
                     for fr, o, _ in (frames(*sf, "--crf", crf, "--trellis", t) for t in "01")]
            check(worst[0] > worst[1] - BLUR_DROP, f"a swinging texture, each frame {what}, at --crf {crf}: "
                  f"worst B {worst[0]:.1f} dB, {worst[1]:.1f} with RDOQ")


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

        src = os.path.join(d, "grain.y4m")
        grain(src, [8, 48, 88] * 20)
        runs = {encode(enc, src, *sf, "--keyint", "12", "--gop-threads", "4")[0] for _ in range(16)}
        check(len(runs) == 1, f"--threads 1 --gop-threads 4: {len(runs)} different files in 16 runs")

        src = os.path.join(d, "scroll.y4m")
        still = text(200, 32, 1)[0]
        lines = [still[W * y:W * (y + 1)] for y in range(H)]
        side = pan([a + b for a, b in zip(lines, lines[40:] + lines[:40])], 14, 24)
        for what, pics in ("up 10", text(200, 32, 32, step=10)), ("up 14", text(200, 32, 32, step=14)), ("left 14", side):
            write(src, pics)
            for preset in "medium", "veryfast", "superfast":
                b3, b0 = (len(encode(enc, src, "--preset", preset, "--crf", "26", *b)[0]) for b in ((), ("--bframes", "0")))
                check(b3 < 1.5 * b0, f"{preset}, text moving {what} px a frame: {b3 / b0:.2f}x the bytes of --bframes 0")
        fast = "medium", "veryfast", "superfast"
        on8 = "--threads", "8", "--gop-threads", "8"
        for step in 14, 23:
            # umh finds the scroll by luck, so one clip can take half again as much
            t8 = t1 = 0
            for colors in (200, 24), (60, 24), (24, 220):
                write(src, text(*colors, 24, step=step))
                for crf in "22", "26", "30":
                    t8 += len(encode(enc, src, "--preset", "slow", "--crf", crf, *on8)[0])
                    t1 += len(encode(enc, src, "--preset", "slow", "--crf", crf)[0])
            check(t8 < 1.3 * t1, f"slow, text moving up {step} px a frame: nine encodes take {t8 / t1:.2f}x the bytes on 8 threads")
        for what, pics in ("up 14", text(200, 32, 32, step=14)), ("down 34", text(200, 32, 32, step=34)[::-1]):
            write(src, pics)
            for preset in fast:
                t8, t1 = (len(encode(enc, src, "--preset", preset, "--crf", "26", *t)[0]) for t in (on8, ()))
                check(t8 < 1.1 * t1, f"{preset}, text moving {what} px a frame: {t8 / t1:.2f}x the bytes on 8 threads")

        strip12 = [b"".join(bytes([220]) * (W - 44) + f[W * y + W - 44:W * (y + 1)] for y in range(H)) for f in text(24, 220, 24, step=12)]
        for what, pics, args in (("a narrow strip of text", strip12, ("--preset", "slow")),
                                 ("a key every 12 frames", text(200, 32, 36, step=24), ("--preset", "veryfast", "--keyint", "12", "--control", os.devnull))):
            write(src, pics)        # --control: one encoder codes past the key frames
            t8, t1 = (len(encode(enc, src, *args, "--crf", "26", "--threads", t)[0]) for t in ("8", "1"))
            check(t8 < 1.1 * t1, f"{what}, scrolling: {t8 / t1:.2f}x the bytes on 8 threads")
        for what, pics in ("up 16", text(200, 32, 48, step=16)), ("down 34", text(200, 32, 48, step=34)[::-1]):
            write(src, pics)
            for t in "1", "8":
                shut, opened = (len(encode(enc, src, "--preset", "veryfast", "--crf", "26", "--keyint", "12",
                                           "--no-scenecut", "--threads", t, *o)[0]) for o in ((), ("--open-gop",)))
                check(opened < shut, f"text moving {what} px a frame, {t} threads: {opened / shut:.2f}x the bytes with --open-gop")

        page = text(200, 32, 48, step=14)
        cuts = [(page, text(60, 220, 48, step=10))[k // 10 % 2][k] for k in range(48)]
        for what, pics, most in (("text moving up 14 px a frame", page, 1.2),
                                 ("text moving down 34 px a frame", text(200, 32, 48, step=34)[::-1], 1.2),
                                 ("text moving back and forth", [page[min(k % 24, 24 - k % 24)] for k in range(48)], 1.2)):
            write(src, pics)
            b7, b3 = (len(encode(enc, src, "--crf", "26", "--bframes", b)[0]) for b in "73")
            check(b7 < most * b3, f"{what}: {b7 / b3:.2f}x the bytes of 3 B frames with 7")
        faint = text(138, 186, 48), pan([bytes(v - 53 for v in r) for r in blobs(5, W + 4 * 48, 48, 6)], 4, 48)
        for what, pics in (("a cut every 10 frames", cuts),
                           ("a cut every 6 frames, faint text or a dim blur", [faint[k // 6 % 2][k] for k in range(48)])):
            write(src, pics)
            for preset in "veryfast", "medium":
                on, off = (len(encode(enc, src, "--crf", "26", "--preset", preset, *w)[0]) for w in ((), ("--weightp", "0")))
                check(on < 1.01 * off, f"{what}, {preset}: {on / off:.3f}x the bytes with weights")

        gauss = random.Random(4).gauss
        write(src, [bytes(int(gauss(110 + 5 * (k % 2), 2)) for _ in range(W * H)) for k in range(24)])
        on, off = (len(encode(enc, src, "--crf", "26", "--preset", "veryfast", *w)[0]) for w in ((), ("--weightp", "0")))
        check(on < .5 * off, f"grain on a plain wall flickers: {on / off:.2f}x the bytes with weights")

        rng = random.Random(4)
        tiles = cells(cells([bytes(rng.choices(range(40, 200), k=(W + 48) // 4)) for _ in range(H // 4)]))
        write(src, [f.translate(bytes(min(255, int(v * (1 + .25 * math.sin(k * .8)))) for v in range(256))) for k, f in enumerate(pan(tiles, 1, 48))])
        on, off = (len(encode(enc, src, "--crf", "26", "--preset", "veryfast", *w)[0]) for w in ((), ("--weightp", "0")))
        check(on < .45 * off, f"light pulses on a slow pan of small tiles: {on / off:.2f}x the bytes with weights")

        for what, rows, gain, lift, lit in (("three frames in 12 of a pan are half as bright", blobs(4, W + 24 * 48, 16, 60), .5, 0, (3, 4, 5)),
                                            ("one frame in 12 of a pan is brighter and clips", blobs(4, W + 24 * 48, 8, 90), 1.6, 40, (4,))):
            write(src, [f.translate(bytes(min(255, int((v + lift) * (gain if k % 12 in lit else 1))) for v in range(256)))
                        for k, f in enumerate(pan(rows, 24, 48))])
            for preset in "veryfast", "medium":
                on, off = (len(encode(enc, src, "--crf", "26", "--preset", preset, *w)[0]) for w in ((), ("--weightp", "0")))
                check(on < 0.8 * off, f"{what}, {preset}: {on / off:.2f}x the bytes with weights")

        shot, page = pan(blobs(4, W + 2 * 48, 16, 60), 2, 48), text(200, 150, 48, step=0)
        for what, pics, preset in (("two shots in turns of 4 frames", [(shot, page)[k // 4 % 2][k] for k in range(48)], "medium"),
                                   ("a black frame every 4", [bytes([16]) * (W * H) if k % 4 == 3 else f for k, f in enumerate(shot)], "veryfast")):
            write(src, pics)
            on, off = (len(encode(enc, src, "--crf", "26", "--preset", preset, "--b-adapt", a)[0]) for a in "10")
            check(on < 1.1 * off, f"{what}, {preset}: {on / off:.2f}x the bytes of a fixed cadence")

        page = text(200, 32, 48, step=10)
        write(src, [b"".join(page[0][y:y + W // 2] + f[y + W // 2:y + W] for y in range(0, W * H, W)) for f in page])
        b3, b0 = (len(encode(enc, src, "--crf", "26", "--bframes", b)[0]) for b in "30")
        check(b3 < b0, f"text moving beside a still page: {b3 / b0:.2f}x the bytes with B frames")

        write(src, pan(blobs(4, W + 8 * 48, 16, 60), 8, 48))
        auto, *fixed = (len(encode(enc, src, "--preset", "veryfast", "--qp", "46", "--threads", "1", "--direct", m)[0])
                        for m in ("auto", "spatial", "temporal"))
        check(auto < 1.12 * min(fixed), f"a pan at QP 46: {auto / min(fixed):.2f}x the bytes of the better direct mode with auto")

        write(src, text(200, 32, 48, step=34)[::-1])
        stats = os.path.join(d, "s.json")
        encode(enc, src, "--crf", "26", "--frame-stats", stats)
        by = [r["bytes"] for r in sorted(map(json.loads, open(stats)), key=lambda r: r["frame"])]
        check(sum(by[40:]) < 1.4 * sum(by[32:40]), f"text moving down 34 px a frame: {sum(by[40:]) / sum(by[32:40]):.2f}x the bytes in the last 8 frames")

        faint, rec = text(60, 40, 24, step=12)[::-1], os.path.join(d, "r.yuv")
        write(src, faint)
        encode(enc, src, "--preset", "veryfast", "--bframes", "3", "--bitrate", "100", "--dump-recon", rec)
        worst = min(map(psnr, faint, lumas(rec)))
        check(worst > 36, f"faint text moving down 12 px a frame at 100 kbit/s: worst frame {worst:.1f} dB")

        rng = random.Random(1)
        mist = [bytes(100 + rng.randrange(2) for _ in range(W * H)) for _ in range(12)]
        write(src, [mist[k // 2] for k in range(24)])
        encode(enc, src, "--bitrate", "100", "--frame-stats", stats)
        nb = sum(r["type"] == "B" for r in map(json.loads, open(stats)))
        check(nb > 12, f"a faint picture that changes every second frame: {nb} of 24 frames are B")

        rng = random.Random(1)
        noise = [bytes(84 + rng.randrange(7) for _ in range(W * H)) for _ in range(9)]
        for n in 2, 3:
            write(src, noise[:n] + page)
            encode(enc, src, "--bitrate", "400", "--vbv-maxrate", "400", "--vbv-bufsize", "400", "--frame-stats", stats)
            most = max(r["bytes"] for r in map(json.loads, open(stats))) * 8 / 400e3
            check(most < 0.4, f"{n} noisy frames before a cut, CBR: the largest frame takes {most:.0%} of the buffer")
            encode(enc, src, "--bitrate", "100", "--vbv-maxrate", "100", "--vbv-bufsize", "100", "--frame-stats", stats)
            q = next(r["qp"] for r in map(json.loads, open(stats)) if r["frame"] > n and r["type"] == "P")
            check(q < 50, f"{n} noisy frames before a cut, CBR: the P after the cut is coded at QP {q}")
            write(src, page[:1] * 30 + noise[:n] + page)
            encode(enc, src, "--bitrate", "200", "--vbv-maxrate", "200", "--vbv-bufsize", "200", "--frame-stats", stats)
            q = max(r["qp"] for r in map(json.loads, open(stats)) if 0 <= r["frame"] - 30 - n < 4)
            check(q < 45, f"30 still and {n} noisy frames before a cut, CBR: the 4 frames from the cut are coded at up to QP {q}")
            write(src, noise[:1] * n + page)
            encode(enc, src, "--bitrate", "400", "--frame-stats", stats)
            q = {r["frame"]: r["qp"] for r in map(json.loads, open(stats))}
            check(q[n] > q[0], f"a noisy frame {n} times before a cut, ABR: the cut is coded at QP {q[n]}, the opening at {q[0]}")
        for still, n, rate in (0, 2, 1600), (0, 3, 1600), (30, 9, 800):
            write(src, page[:1] * still + noise[:n] + page)
            encode(enc, src, "--bitrate", str(rate), "--vbv-maxrate", str(rate * 3 // 2), "--vbv-bufsize", str(rate * 3 // 2), "--frame-stats", stats)
            q = next(r["qp"] for r in map(json.loads, open(stats)) if r["frame"] >= still + n and r["type"] != "B")
            check(q < 39, f"{still} still and {n} noisy frames before a cut, capped VBR: the first P after the cut is coded at QP {q}")

        write(src, page[:20] + [bytes([16]) * (W * H)] * 20 + page[20:36])
        encode(enc, src, "--preset", "veryfast", "--bitrate", "200", "--threads", "8", "--frame-stats", stats)
        q = next(r["qp"] for r in map(json.loads, open(stats)) if r["frame"] == 55)
        check(q < 48, f"text, black and text again, ABR on 8 threads: the last frame is coded at QP {q}")

        src = os.path.join(d, "noise.y4m")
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
        subme1(enc, d, check, "--dev-knobs" in sys.argv)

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
            hrd, plain = cpu(enc, src, (*sf, "--bitrate", "200", "--vbv-maxrate", "200", "--vbv-bufsize", "25",
                                        "--nal-hrd", "cbr"), (*sf, "--qp", "40"))
            check(hrd < 2.2 * plain, f"window {window}: --nal-hrd takes {hrd / plain:.2f}x the CPU of --qp 40")
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
