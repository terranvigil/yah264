#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""capped_crf_check.py - CRF under a VBV keeps its keyframes and holds the buffer.

    python3 tests/capped_crf_check.py path/to/cli/y264 [--dev-knobs]

keys    a noisy textured pan. A key costs many frames of arrival and the frames
        between keys almost nothing, so the buffer can pay for every key: each
        must come out near its QP without the cap.
tight   the same pan with a buffer too small for a key at that QP.
trickle the same pan at a cap its P frames alone nearly fill, where only the
        reserve they plan for keeps the buffer from running dry.
raised  the pan under more noise, where the buffer raises every key. The next P
        may not be finer than the key, or it codes the key's picture again.
steady  the same texture under heavy fresh noise, over the cap at any CRF. The
        anchors' QP must settle: few steps of 6 or more between neighbors.
forced  that clip with a run of frames at a fixed fine QP, from a zone and from a
        QP file, and a zone that asks for four times the bits. The frames after
        it must come back to the QP they have without it.
busy    that clip in short parallel GOPs. A key that takes its GOP's budget
        leaves the P frames after it at a far higher QP.
join    parallel GOPs. Each must leave the buffer at the level the next one
        assumes, on its own.
burst   black, then noise at full swing: the first P that sees it is coded on a
        thread pool, where a wrong guess at its size is an underflow.
smooth  a table of starved cells, each with the highest QP a P frame may take and
        the most it may step: parallel GOPs of noise, fine texture and strokes,
        with and without a lookahead, and bursts out of black.
refresh the still page and the noise under intra refresh, where the cut between
        them has no key.
spent   short parallel GOPs that open on a cheap stretch: the last frames before
        the join can't make up for a burst.
turned  the page and the noise by turns, at caps near what QP 51 codes to.
        A key of the page that its buffer can pay for keeps its fine blocks.
        And soft noise the lookahead finds simpler than the page before it.
drained bursts out of black in long parallel GOPs, at a cap near what QP 51 codes
        to. Each must still hand its buffer on.
eased   heavy noise, then a still texture. The P frames must come back to a fine
        QP, whether a key or a P frame starts the easy part.
qpmin   a --qpmin well above the CRF QP. The buffer must raise frames from there.
        Under a cap that doesn't bind, anchors code at it and B frames at their
        offset over it, at most --crf-max. One that holds no frame changes
        nothing around a forced QP.
slices  a picture in slices is one picture to the buffer.
fade    black, then noise. The black key says nothing about the noise, which must
        still get the cap's bits.
slack   content that fits its cap at the CRF QP keeps it. A free encode under a
        huge cap is walked for the smallest cap that holds it. Capped at a
        multiple of that, size and every key's QP must match. The pan, a still
        page, the strokes and two seconds of page against two of heavy noise,
        with one encoder, serial and with its bursts overlapped, and as
        parallel GOPs.
onset   the pan turning to heavy noise, which codes many times what the frames
        before it did. At four threads two bursts are in flight, and the buffer
        must still have held both when the second one started.
lull    noise that stops, under a cap the whole clip fits. The frames in flight
        must not make the ones after them look too big: every anchor keeps its QP.
return  noise that stops and comes back. An anchor far finer than the last one is
        measured before the next burst starts. Otherwise that burst starves.
overlap (a -Ddev_knobs=true build) one encoder overlaps its bursts, which moves
        its QPs. Parallel GOPs that hand their buffer on don't.
window  one reference and B frames: the stream keeps the previous anchor beside
        the two pictures of the mini-GOP and its own, four in all.

Each stream's buffer is walked by scripts/vbv_check.py and may not underflow.
keys, tight, raised and steady run at one thread, on one encoder with a thread
pool and as parallel GOPs.
"""
import json, os, random, shlex, subprocess, sys, tempfile

SCRIPTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts")
sys.path.insert(0, SCRIPTS)
from vbv_check import parse_aus  # noqa: E402
import h264_syntax as hs  # noqa: E402

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, FPS = 320, 192, 30
JOIN = 0.71875      # the share of the buffer a joined GOP assumes


def clip(path, n, step, noise, onset=None, loud=0):
    """n frames of a random 8x8-block texture panning step px a frame, plus
    fresh noise of up to +-noise, +-loud from frame onset on"""
    rng = random.Random(7)
    span = W + n * step
    cells = [[rng.randrange(40, 216) for _ in range(span // 8 + 1)] for _ in range(H // 8)]
    quiet, noisy = ([[r.randrange(-a, a + 1) for _ in range(span + 997)] for _ in range(16)]
                    for r, a in ((rng, noise), (random.Random(8), loud)))
    base = [[c for c in row for _ in range(8)][:span] for row in cells]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for i in range(n):
            f.write(b"FRAME\n")
            fresh = quiet if onset is None or i < onset else noisy
            for y in range(H):
                at = i * step
                row, nz = base[y // 8][at:at + W], fresh[rng.randrange(16)]
                k = rng.randrange(997)
                f.write(bytes(min(max(a + b, 0), 255) for a, b in zip(row, nz[k:k + W])))
            f.write(b"\x80" * (W * H // 2))


def bursts(path, n, on):
    """black, with full-swing noise in the frames where on(i)"""
    rng = random.Random(3)
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for i in range(n):
            luma = bytes(rng.choices(range(20, 220), k=W * H)) if on(i) else b"\x10" * (W * H)
            f.write(b"FRAME\n" + luma + b"\x80" * (W * H // 2))


def strokes(path, n):
    """rows of one-pixel strokes on black, scrolling up two rows a frame"""
    rng = random.Random(5)
    rows = [bytes(b if rng.random() < 0.5 else 16 for b in rng.choices([16, 235], k=W))
            if y % 16 < 8 else b"\x10" * W for y in range(H + 2 * n)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for i in range(n):
            f.write(b"FRAME\n" + b"".join(rows[2 * i:2 * i + H]) + b"\x80" * (W * H // 2))


def turns(path, n, period):
    """a still page and the heavy-noise pan, period frames each in turn"""
    rng = random.Random(11)
    page = b"".join(bytes(rng.choices([40, 200], k=W)) if y % 12 < 6 else b"\xc8" * W for y in range(H))
    noise = path + ".noise"
    clip(noise, n, 3, 12)
    size = W * H * 3 // 2 + 6
    with open(noise, "rb") as g, open(path, "wb") as f:
        f.write(g.readline())
        for i in range(n):
            frame = g.read(size)
            f.write(frame if i // period % 2 else b"FRAME\n" + page + b"\x80" * (W * H // 2))


def eased(path):
    """two seconds of the pan under heavy noise, then four of a still texture"""
    size = W * H * 3 // 2 + 6
    clip(path + ".loud", 60, 3, 38)
    clip(path + ".still", 120, 0, 0)
    with open(path + ".loud", "rb") as a, open(path + ".still", "rb") as b, open(path, "wb") as f:
        f.write(a.read())
        b.readline()
        f.write(b.read(120 * size))


def comes_back(path, n, period):
    """the pan, under heavy noise and without it by turns, period frames each"""
    size = W * H * 3 // 2 + 6
    clip(path + ".loud", n, 1, 38)
    clip(path + ".still", n, 1, 0)
    with open(path + ".loud", "rb") as a, open(path + ".still", "rb") as b, open(path, "wb") as f:
        f.write(a.readline())
        b.readline()
        for i in range(n):
            loud, still = a.read(size), b.read(size)
            f.write(still if i // period % 2 else loud)


def specks(path, n, period):
    """a still page of dots, and soft noise in the last quarter of every period frames"""
    rng = random.Random(3)
    page = b"".join(bytes(rng.choices([30, 225], k=W)) if y % 12 < 7 else b"\xe1" * W for y in range(H))
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n" % (W, H, FPS))
        for i in range(n):
            luma = bytes(rng.choices(range(98, 159), k=W * H)) if i % period >= period * 3 // 4 else page
            f.write(b"FRAME\n" + luma + b"\x80" * (W * H // 2))


def holds(aus, kbps):
    """the stream fits a cap of kbps with a buffer of two seconds"""
    size = fill = kbps * 2000
    for i, a in enumerate(aus):
        fill = min(fill + (kbps * 1000 / FPS if i else 0), size) - a[0] * 8
        if fill < 0:
            return False
    return True


def exits(frames, kbps, kbit):
    """how full each GOP leaves the buffer, coded alone from what it assumes"""
    size, fill, out = kbit * 1000, kbit * 1000, []
    for a, b in zip(frames, frames[1:] + [None]):
        fill = min(fill - a["bytes"] * 8 + kbps * 1000 / FPS, size)
        if b and b["gop"] != a["gop"]:
            out.append(round(fill / size, 3))
            fill = JOIN * size
    return out


def encode(cli, src, out, opts, kbps=0, kbit=0, env=None):
    st = out + ".json"
    cap = ["--vbv-maxrate", str(kbps), "--vbv-bufsize", str(kbit)] if kbps else []
    r = subprocess.run(WRAP + [cli, "--input-y4m", src, "-o", out, "--frame-stats", st, *cap,
                               "--crf", "21", "--scenecut", "0", *opts],
                       capture_output=True, text=True, env={**os.environ, **(env or {})})
    if r.returncode:
        sys.exit(f"capped_crf: encode failed: {r.stderr[-500:]}")
    with open(st) as f:
        frames = sorted(map(json.loads, f), key=lambda d: d["frame"])
    if not cap:
        return frames
    aus = parse_aus(open(out, "rb").read())
    v = subprocess.run([sys.executable, os.path.join(SCRIPTS, "vbv_check.py"), out, "--quiet",
                        "--maxrate", str(kbps), "--bufsize", str(kbit), "--fps", str(FPS)],
                       capture_output=True, text=True)
    return frames, aus, v.returncode == 0, "buffer: " + v.stdout.strip().rpartition("], ")[2]


def main():
    cli = sys.argv[1]
    bad = 0

    def want(ok, what):
        nonlocal bad
        print("  ok  " if ok else "  FAIL", what)
        bad += not ok

    with tempfile.TemporaryDirectory(prefix="yah264-cappedcrf-") as d:
        pan, hard, out = (os.path.join(d, n) for n in ("pan.y4m", "hard.y4m", "o.264"))
        clip(pan, 180, 1, 2)
        clip(hard, 120, 3, 24)
        noisy = os.path.join(d, "noisy.y4m")
        clip(noisy, 180, 1, 10)
        gop45 = ["--keyint", "45", "--min-keyint", "45"]
        free = max(f["qp"] for f in encode(cli, pan, out, gop45) if f["idr"])
        for t in (1, 4):
            th = ["--threads", str(t)]
            fr, aus, held, buf = encode(cli, pan, out, gop45 + th, 100, 200)
            keys = [a[0] * 8 // 1000 for a in aus if a[1] == 5]
            qps = [f["qp"] for f in fr if f["idr"]]
            want(len(keys) == 4 and len(qps) == 4, f"keys t{t}: 4 keys")
            want(min(keys) >= 0.6 * keys[0], f"keys t{t}: later keys near the first in size, {keys} kbit")
            # one thread carries the buffer and the costs from key to key
            want(max(qps) <= free + (5 if t > 1 else 0), f"keys t{t}: key QPs {qps} against {free} without the cap")
            want(held, f"keys t{t}: {buf}")

            fr, aus, held, buf = encode(cli, pan, out, gop45 + th, 100, 40)
            worst = max(f["qp"] for f in fr if f["idr"])
            want(free < worst < 48, f"tight t{t}: the buffer raises a key, to QP {worst}")
            want(held, f"tight t{t}: {buf}")

            fr, _, held, buf = encode(cli, noisy, out, gop45 + th, 60, 60)
            pairs = [(f["qp"], next(p["qp"] for p in fr[f["frame"] + 1:] if p["type"] == "P"))
                     for f in fr if f["idr"]]
            want(all(k <= p for k, p in pairs) and max(k for k, _ in pairs) < 48,
                 f"raised t{t}: key and next P at QP {pairs}")
            want(held, f"raised t{t}: {buf}")

            fr, _, held, buf = encode(cli, hard, out, ["--keyint", "250"] + th, 1000, 2000)
            q = [f["qp"] for f in fr if f["type"] == "P"]
            jumps = sum(abs(a - b) >= 6 for a, b in zip(q, q[1:]))
            want(max(q) >= 30, f"steady t{t}: the cap binds, QP up to {max(q)}")
            want(jumps * 10 <= len(q), f"steady t{t}: {jumps} of {len(q)} anchors step 6 QP or more")
            want(held, f"steady t{t}: {buf}")

        _, _, held, buf = encode(cli, pan, out, ["--threads", "1", "--keyint", "90", "--scenecut", "40",
                                                 "--crf", "16", "--preset", "medium"], 20, 40)
        want(held, f"trickle: {buf}")

        one = ["--keyint", "250", "--threads", "1"]
        plan = os.path.join(d, "qp.txt")
        with open(plan, "w") as f:
            f.write("40 P 14\n43 P 14\n")
        cap = (1000, 2000)
        after = lambda fr: [f["qp"] for f in fr if f["type"] == "P" and f["frame"] >= 72]
        base = sum(after(encode(cli, hard, out, one, *cap)[0]))
        for name, opts in (("zone q", ["--zones", "40,46,q=18"]), ("qpfile", ["--qpfile", plan]),
                           ("zone b", ["--zones", "40,46,b=4"])):
            fr, _, held, buf = encode(cli, hard, out, one + opts, *cap)
            q = after(fr)
            want(abs(sum(q) - base) <= 3 * len(q), f"forced, {name}: P frames after it at QP {q}")
            want(held, f"forced, {name}: {buf}")
            if name == "zone b":
                q = [f["qp"] for f in fr if f["type"] == "P" and 30 <= f["frame"] < 72]
                want(max(abs(a - b) for a, b in zip(q, q[1:])) < 6, f"forced, {name}: P frames around it at QP {q}")

        def gops(k, *opts):
            return ["--keyint", str(k), "--min-keyint", str(k), "--threads", "8", *opts]

        fr, _, held, buf = encode(cli, noisy, out, gops(30), 300, 300)
        worst = max(f["qp"] for f in fr if f["type"] == "P")
        want(worst <= 38, f"busy: P frames up to QP {worst}")
        want(held, f"busy: {buf}")

        fr, _, held, buf = encode(cli, hard, out, gops(15, "--bframes", "6"), 1000, 1000)
        left = exits(fr, 1000, 1000)
        want(len(left) == 7 and min(left) >= JOIN, f"join: GOPs leave the buffer at {left}")
        want(held, f"join: {buf}")

        flash = os.path.join(d, "flash.y4m")
        bursts(flash, 150, lambda i: i % 60 >= 22)
        fr, _, held, buf = encode(cli, flash, out, gops(45, "--cavlc"), 300, 150)
        want(held, f"burst: {buf}")

        thin = os.path.join(d, "thin.y4m")
        strokes(thin, 150)
        flick, single = os.path.join(d, "flick.y4m"), ["--dump-recon", os.devnull, "--threads"]
        bursts(flick, 150, lambda i: (i // 20) % 2)
        for name, src, opts, kbps, kbit, top, step in (
                ("noise in GOPs", noisy, gops(24), 300, 300, 37, 9),
                ("texture in GOPs", hard, gops(24), 1000, 1000, 43, 11),
                ("long GOPs", hard, gops(45, "--preset", "veryfast"), 800, 800, 47, 16),
                ("texture, long B runs", hard, gops(45, "--preset", "superfast", "--bframes", "6"), 1300, 1300, 36, 8),
                ("texture, buffer carried", hard, ["--threads", "1", "--keyint", "24", "--min-keyint", "24",
                                                    "--preset", "superfast", "--bframes", "6"], 1300, 1300, 36, 8),
                ("bursts, one buffer", flick, ["--threads", "1", "--keyint", "30", "--scenecut", "40",
                                               "--preset", "superfast", "--subme", "2", "--bframes", "6"], 60, 60, 51, 0),
                ("strokes, short buffer", thin, single + ["1", "--keyint", "250"], 300, 150, 47, 6),
                ("strokes, no lookahead", thin, gops(24, "--preset", "superfast"), 200, 400, 50, 0),
                ("bursts in GOPs", flick, gops(24, "--preset", "superfast"), 1000, 500, 51, 0)):
            fr, _, held, buf = encode(cli, src, out, opts, kbps, kbit)
            q = [f["qp"] for f in fr if f["type"] == "P"]
            most = max(abs(a - b) for a, b in zip(q, q[1:]))
            want(max(q) <= top and (not step or most <= step),
                 f"smooth, {name}: P frames up to QP {max(q)}, steps up to {most}")
            want(held, f"smooth, {name}: {buf}")

        turn, turn30 = os.path.join(d, "turn.y4m"), os.path.join(d, "turn30.y4m")
        turns(turn, 240, 60)
        turns(turn30, 240, 30)
        _, _, held, buf = encode(cli, turn, out, single + ["8", "--keyint", "60", "--scenecut", "40", "--crf", "16",
                                                            "--preset", "fast", "--intra-refresh", "--bframes", "0"],
                                 750, 1500)
        want(held, f"refresh: {buf}")
        _, _, held, buf = encode(cli, turn30, out, gops(45, "--preset", "medium"), 150, 150)
        want(held, f"spent: {buf}")

        for name, period, opts, kbps, kbit in (
                ("page keys", 23, ["--threads", "4"], 80, 40),
                ("page keys in fields", 21, ["--threads", "1", "--tff"], 65, 32),
                ("a cut on a pool", 19, ["--threads", "8"], 60, 60),
                ("second fields", 17, ["--threads", "1", "--tff"], 65, 32)):
            turns(turn30, 120, period)
            _, _, held, buf = encode(cli, turn30, out, ["--keyint", "24", "--preset", "veryfast", *opts], kbps, kbit)
            want(held, f"turned, {name}: {buf}")
        turns(turn30, 60, 60)
        _, aus, held, buf = encode(cli, turn30, out, ["--threads", "1", "--keyint", "30", "--preset", "veryfast"], 120, 45)
        keys = [a[0] * 8 // 1000 for a in aus if a[1] == 5]
        want(min(keys) >= 28 and held, f"turned, still page: keys of {keys} kbit, {buf}")
        comes_back(turn30, 120, 18)
        _, _, held, buf = encode(cli, turn30, out, ["--threads", "4", "--keyint", "250", "--preset", "superfast"], 140, 70)
        want(held, f"turned, noise again: {buf}")
        specks(turn30, 120, 40)
        _, _, held, buf = encode(cli, turn30, out, ["--threads", "4", "--keyint", "250", "--preset", "superfast"], 150, 150)
        want(held, f"turned, soft noise: {buf}")
        _, _, held, buf = encode(cli, turn30, out, ["--threads", "12", "--keyint", "24", "--min-keyint", "24",
                                                    "--preset", "veryfast"], 65, 97)
        want(held, f"turned, handed on: {buf}")

        long = os.path.join(d, "long.y4m")
        bursts(long, 360, lambda i: (i // 50) % 2)
        fr, _, held, buf = encode(cli, long, out, ["--keyint", "180", "--min-keyint", "180", "--threads", "4",
                                                    "--preset", "fast"], 150, 150)
        left = exits(fr, 150, 150)
        want(len(left) == 1 and min(left) >= JOIN, f"drained: GOPs leave the buffer at {left}")
        want(held, f"drained: {buf}")

        ease = os.path.join(d, "ease.y4m")
        eased(ease)
        for name, kbit, late in (("from the key", 600, 1), ("from a P frame", 300, 6)):
            fr, _, held, buf = encode(cli, ease, out, ["--threads", "1", "--keyint", "250", "--scenecut", "40",
                                                       "--preset", "veryfast"], 300, kbit)
            q = [f["qp"] for f in fr if f["type"] == "P" and f["frame"] >= 60]
            want(next((i for i, x in enumerate(q) if x <= 30), len(q)) <= late, f"eased, {name}: P frames at QP {q[:14]}")
            want(held, f"eased, {name}: {buf}")

        _, _, held, buf = encode(cli, noisy, out, single + ["8", "--keyint", "30", "--scenecut", "40", "--crf", "16",
                                                             "--preset", "superfast", "--qpmin", "24"], 70, 70)
        want(held, f"qpmin: {buf}")
        slack = single + ["1", "--crf", "14", "--keyint", "12", "--open-gop"]
        for how, most in ([], 31), (["--crf-max", "29"], 29):
            fr = encode(cli, pan, out, slack + ["--qpmin", "28", *how], 50000, 100000)[0]
            anchors, bs = ({f["qp"] for f in fr if (f["type"] == "B") == b} for b in (False, True))
            want(anchors == {28} and min(bs) > 28 and max(bs) <= most,
                 f"qpmin, slack {' '.join(how)}: anchors at QP {sorted(anchors)}, B frames at {sorted(bs)}")
        with open(plan, "w") as f:
            f.write("40 P 40\n44 P 40\n")
        plain, low = ([f["qp"] for f in encode(cli, pan, out, single + ["1", "--qpfile", plan, *opts], 50000, 100000)[0]]
                     for opts in ([], ["--qpmin", "10"]))
        want(plain == low, f"qpmin, qpfile: QPs around the forced frames {low[36:48]}, {plain[36:48]} without --qpmin")
        _, _, held, buf = encode(cli, hard, out, single + ["8", "--keyint", "45", "--scenecut", "40", "--crf", "18",
                                                            "--preset", "veryfast", "--slices", "4"], 875, 875)
        want(held, f"slices: {buf}")

        _, aus, held, buf = encode(cli, flick, out, gops(24, "--bframes", "6"), 300, 300)
        rate = sum(a[0] for a in aus) * 8 * FPS / len(aus) / 1000
        want(rate >= 185, f"fade: {rate:.0f} of 300 kbit/s spent")
        want(held, f"fade: {buf}")

        still = os.path.join(d, "still.y4m")
        clip(still, 180, 0, 0)
        lone = ["--dump-recon", os.devnull, "--keyint", "90", "--min-keyint", "90"]
        for name, src in (("pan", pan), ("still", still), ("strokes", thin), ("turns", turn)):
            for how, opts, times in (("t1", lone + ["--threads", "1"], (1.2, 2)),
                                     ("t4", lone + ["--threads", "4"], (1.2, 2)),
                                     ("t4 overlapped", ["--keyint", "300", "--threads", "4"], (1.2, 2)),
                                     ("gops", gops(60), (2.5,) if name != "turns" else ())):
                if not times:
                    continue
                fr0, aus, _, _ = encode(cli, src, out, opts, 400000, 800000)
                least = next(k for k in range(8, 400000) if holds(aus, k))
                for x in times:
                    kbps = round(least * x)
                    fr, got, held, buf = encode(cli, src, out, opts, kbps, 2 * kbps)
                    size = sum(a[0] for a in got) / sum(a[0] for a in aus) - 1
                    keys = [a["qp"] - b["qp"] for a, b in zip(fr, fr0) if b["idr"]]
                    want(abs(size) <= 0.01 and not any(keys) and held,
                         f"slack {name} {how}: {x}x the least cap, size {size:+.1%}, keys {keys} QP off")
        fast = ["--keyint", "250", "--threads", "4", "--preset", "superfast"]
        for noise, caps in ((8, ((200, 400), (300, 300))), (12, ((600, 600),))):
            clip(pan, 107, 1, noise, 91, 40)
            for kbps, kbit in caps:
                _, _, held, buf = encode(cli, pan, out, fast, kbps, kbit)
                want(held, f"onset {noise}, {kbps}/{kbit}: {buf}")

        clip(pan, 100, 0, 24, 40, 1)
        lull = ["--keyint", "250", "--threads", "4", "--preset", "veryfast", "--bframes", "2", "--crf", "16"]
        free, capped = ([f["qp"] for f in encode(cli, pan, out, lull, r, z)[0] if f["type"] != "B"]
                        for r, z in ((400000, 800000), (2700, 4050)))
        want(capped == free, f"lull: anchors {[a - b for a, b in zip(capped, free)]} QP off")

        comes_back(pan, 150, 40)
        for kbps in (703, 777):
            fr, _, held, buf = encode(cli, pan, out, ["--keyint", "250", "--threads", "8", "--preset", "superfast",
                                                      "--crf", "18"], kbps, 2 * kbps)
            q = [f["qp"] for f in fr if f["type"] != "B"]
            want(max(q) <= 41 and held, f"return, {kbps}: anchors up to QP {max(q)}, {buf}")

        if "--dev-knobs" in sys.argv:
            for name, opts, moves in (("one encoder", ["--keyint", "250", "--threads", "4"], True),
                                      ("parallel GOPs", ["--keyint", "45", "--threads", "8"], False)):
                off, on = ([(f["qp"], f["bytes"]) for f in encode(
                    cli, hard, out, opts, 1000, 2000, {"Y264_VBV_LAG": v})[0] if f["frame"] < 90]
                    for v in "01")
                want((off != on) == moves, f"overlap, {name}: {sum(a != b for a, b in zip(off, on))} "
                                           "of 90 frames move")

        encode(cli, pan, out, ["--keyint", "250", "--threads", "1", "--preset", "veryfast"], 600, 600)
        with open(out, "rb") as f:
            sps = next(hs.parse_sps(n["rbsp"]) for n in hs.split_nals(f.read()) if n["type"] == 7)
        want(sps["max_num_ref_frames"] == 4, f"window: {sps['max_num_ref_frames']} references")
    print("capped_crf:", "FAIL" if bad else "PASS")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
