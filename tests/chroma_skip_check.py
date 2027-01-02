#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""chroma_skip_check.py - color that moves on its own over scrolling text stays in place.

    python3 tests/chroma_skip_check.py path/to/cli/y264

The luma prediction is exact, so a skipped macroblock costs nothing in luma and
leaves the old color behind. Counts the 8x8 chroma blocks whose mean absolute
error is over 12 (8-bit scale) in the encoder's own pictures.
"""
import array, os, random, shlex, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 320, 192, 32
SCROLL, SLIDE, BAR, LIMIT = 6, 6, 40, 12


def frames():
    rng = random.Random(1)
    rows = []
    for y in range(H + SCROLL * N):
        if y % 2 == 0:
            line = bytes(v for x in range(W // 2) for v in (40 if y % 26 < 18 and x % 6 < 5 and rng.random() < .4 else 235,) * 2)
        rows.append(line)
    for n in range(N):
        bars = [bytes(156 if (x - s) // BAR % 2 else 100 for x in range(W // 2)) for s in (n * SLIDE, -n * SLIDE // 2)]
        yield b"".join(rows[n * SCROLL:n * SCROLL + H]), [b * (H // 2) for b in bars]


def misplaced(src, rec):
    """Bad chroma blocks per frame of a dumped 4:2:0 recon."""
    with open(rec, "rb") as f:
        deep = b"420p10" in f.readline()
        out = []
        for _, chroma in src:
            f.readline()
            f.seek(W * H << deep, 1)
            bad = 0
            for plane in chroma:
                got = f.read(W * H // 4 << deep)
                if deep:
                    got = [v / 4 for v in array.array("H", got)]
                for y in range(0, H // 2, 8):
                    for x in range(0, W // 2, 8):
                        e = sum(abs(got[i] - plane[i]) for r in range(y, y + 8) for i in range(r * W // 2 + x, r * W // 2 + x + 8))
                        bad += e > LIMIT * 64
            out.append(bad)
    return out


def main():
    fail = 0
    with tempfile.TemporaryDirectory(prefix="y264chroma") as d:
        rec = os.path.join(d, "r.y4m")
        src = list(frames())
        for name, tag in (("8", b"420jpeg"), ("10", b"420p10")):
            with open(os.path.join(d, name), "wb") as f:
                f.write(b"YUV4MPEG2 W%d H%d F30:1 Ip A1:1 C%s\n" % (W, H, tag))
                for y, c in src:
                    raw = y + c[0] + c[1]
                    f.write(b"FRAME\n" + (raw if name == "8" else array.array("H", [v * 4 for v in raw]).tobytes()))
        for preset, depth in (("veryfast", "8"), ("medium", "8"), ("slow", "8"), ("medium", "10")):
            subprocess.run([*WRAP, sys.argv[1], "--input-y4m", os.path.join(d, depth), "--preset", preset, "--crf", "30", "--threads", "1",
                            "--no-progress", "--dump-recon", rec, "-o", os.path.join(d, "o.264")],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            bad = misplaced(src, rec)
            ok = sum(bad) <= 20
            fail += not ok
            print(f"{preset} {depth}-bit: {sum(bad)} misplaced chroma blocks, worst frame {max(bad)}: {'ok' if ok else 'FAIL'}")
    return fail > 0


if __name__ == "__main__":
    sys.exit(main())
