#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""lead_check.py - the lookahead's lead and the work done ahead in it move no bits.

    python3 tests/lead_check.py path/to/cli/y264 [--dev-knobs]

With a lead (the default above one thread) the lookahead runs on its own thread
and the next anchor's mb-tree is computed while the current one is coded.
--sync-lookahead 0 turns both off. Each case encodes both ways at a few thread
counts and wants the same bytes. The clip has panning texture, a cut, a fade,
flat frames and frames one block either side of the flat share psy-trellis tests.
With --dev-knobs (a build that reads them) it also reports how many anchors took
the mb-tree computed ahead, and a case where none did fails. There
Y264_PSY_FLAT_LOG=1 makes each slice count its flat blocks itself instead of
taking the lookahead's count, and Y264_MBSUMS=2 leaves two slots for the
lookahead's luma sums, so most pictures find another's and must measure their
own. Neither may move the stream. Without a VBV no input may wait for the mb-tree
computed ahead, and the ring has spare slots only for that. P frames with no B frames
before them must overlap an older burst where a case has some, and no burst may start
behind one while older B frames run. Stalled rows must leave their worker where the rows
of several frames can run, unless they're claimed in pairs, and nowhere else.
One encoder at a bitrate must also flush to the same bytes, wherever the clip ends.
"""
import os, random, re, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 256, 144, 90

# flags, and whether anchors can take their mb-tree from ahead. TYPES: P frames in a row between B runs.
# PAIR: rows claimed in pairs
CASES = [
    ("--preset medium --crf 24", 1),
    ("--preset medium --crf 24 PAIR", 1),
    ("--preset medium --crf 24 --b-adapt 0", 1),
    ("--preset veryfast --crf 26 --b-adapt 0", 1),
    ("--preset veryfast --crf 26 --bframes 0", 1),
    ("--preset fast --crf 24 --bframes 7 --b-adapt 0", 1),
    ("--preset fast --crf 24 --b-adapt 0 --qpfile TYPES", 1),
    ("--preset fast --crf 24 --keyint 24 --rc-lookahead 12", 1),
    ("--preset veryfast --crf 22 --b-adapt 0 --vbv-maxrate 600 --vbv-bufsize 1200", 1),
    ("--preset medium --crf 24 --tff", 1),
    ("--preset fast --crf 26 --open-gop --keyint 30", 0),
    ("--preset fast --crf 24 --sync-lookahead 1", 0),
    ("--preset superfast --crf 26", 0),
    ("--preset superfast --crf 26 --trellis 1", 0),
]

FLUSH = "--preset veryfast --bitrate 150 --rc-lookahead 20 --threads 3"
FLUSH_FRAMES = range(26, 44)


def clip(path):
    r = random.Random(7)
    tex = bytes(r.randrange(40, 200) for _ in range(64 * 64))
    row = [bytes(tex[(y % 64) * 64 + x % 64] for x in range(W + 256)) for y in range(H + 128)]
    chroma = bytes([128]) * (W * H // 2)
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F25:1 Ip A1:1 C420jpeg\n" % (W, H))
        for n in range(N):
            f.write(b"FRAME\n")
            if n >= 70:                                   # flat, with a slow ramp
                g = bytes([60 + (n - 70)])
                k = [16] * 9 if n < 78 else [16] * 6 + [11 + n // 4 % 2, 0, 0]   # flat blocks per row
                f.write(b"".join(g * (16 * k[y // 16]) + row[y][16 * k[y // 16]:W] for y in range(H)))
            else:
                dx, dy = (n * 3) % 256, n if n < 35 else 128 - n
                fade = min(1.0, (70 - n) / 15) if n >= 35 else 1.0
                lut = bytes(int(16 + (v - 16) * fade) if v > 16 else v for v in range(256))
                f.write(b"".join(row[y + dy][dx:dx + W].translate(lut) for y in range(H)))
            f.write(chroma)


def main():
    cli = os.path.abspath(sys.argv[1])
    knobs = "--dev-knobs" in sys.argv
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "s.y4m")
        clip(src)
        types = os.path.join(d, "types")
        with open(types, "w") as f:
            f.writelines("%d P -1\n" % i for i in range(4, N) if i % 9 in (4, 5, 6))
        for flags, ahead in CASES:
            for threads in (3, 8):
                out = []
                for lead, log in ((["--sync-lookahead", "0"], "0"), ([], "1"), ([], "0")):
                    o = os.path.join(d, "o.264")
                    env = dict(os.environ)
                    if knobs:
                        env.update(Y264_MBT_SPLIT="1", Y264_PSY_FLAT_LOG=log, Y264_NTP_PAIR=str(int("PAIR" in flags)))
                        if log == "1":
                            env["Y264_MBSUMS"] = "2"
                    p = subprocess.run([*WRAP, cli, "--input-y4m", src, *flags.replace("TYPES", types).replace("PAIR", "").split(), *lead, "--gop-threads", str(threads),
                                        "--threads", str(threads), "--no-progress", "-o", o], env=env,
                                       capture_output=True, text=True)
                    if p.returncode:
                        print("FAIL %s: exit %d\n%s" % (flags, p.returncode, p.stderr[-400:]))
                        return 1
                    with open(o, "rb") as f:
                        out.append(f.read())
                found = [re.findall(x, p.stderr) for x in
                         (r"\[mbt_ahead\] (\d+) of", r"(\d+) inputs held", r"(\d+) spare slots",
                          r"\[stair\] (\d+) P", r"(\d+) bursts launched too early",
                          r"(\d+) rows parked")]
                took, held, spare, lone, early, parked = (sum(map(int, x)) for x in found)
                vbv = "vbv" in flags
                alone = any(x in flags for x in ("vbv", "--tff", "--bframes 0", "PAIR"))    # one frame's rows at a time, or in pairs
                right = all(found) and (took > 0) == bool(ahead) and (not held or vbv) and (spare > 0) == (ahead and not vbv) and \
                    (lone > 0 or "TYPES" not in flags) and not early and (parked > 0) != alone
                same = out[0] == out[1] == out[2]
                ok = same and (not knobs or right)
                bad += not ok
                print("%s %s, %d threads%s%s" % ("ok  " if ok else "FAIL", flags, threads,
                      "" if same else ": the lead moved the stream" if out[0] != out[2] else ": the lookahead's flat count or luma sums moved it",
                      ", %d mb-trees ahead, %d inputs held, %d spare slots, %d lone P frames overlapped, %d bursts early, %d rows parked" % (took, held, spare, lone, early, parked) if knobs else ""))
        one = os.path.join(d, "one")
        with open(one, "w") as f:       # a control file keeps the CLI to one encoder
            f.write("#livectl 1\n")
        moved = []
        for n in FLUSH_FRAMES:
            out = []
            for lead in (["--sync-lookahead", "0"], []):
                o = os.path.join(d, "o.264")
                p = subprocess.run([*WRAP, cli, "--input-y4m", src, *FLUSH.split(), *lead, "--frames", str(n),
                                    "--control", one, "--no-progress", "-o", o], capture_output=True, text=True)
                if p.returncode:
                    print("FAIL %s: exit %d\n%s" % (FLUSH, p.returncode, p.stderr[-400:]))
                    return 1
                with open(o, "rb") as f:
                    out.append(f.read())
            if out[0] != out[1]:
                moved.append(n)
        bad += bool(moved)
        print("%s %s, one encoder%s" % ("FAIL" if moved else "ok  ", FLUSH,
              ": the lead moved the stream at %s frames" % moved if moved else ""))
    print("%d bad" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
