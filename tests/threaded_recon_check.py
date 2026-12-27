#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""threaded_recon_check.py - threaded encodes decode to the encoder's own
reconstruction.

    python3 tests/threaded_recon_check.py path/to/tools/reconcmp/reconcmp

--dump-recon forces the serial path, so the tests built on it never see the
overlapped rows of a frame pool. A textured pan down is coded on one encoder at
2, 4 and 8 threads, under a bitrate, a bitrate with a VBV, CRF and capped CRF, at
one reference (veryfast) and three (medium), with 3 and 7 B frames. Two more pans
read farther below their own row than the threads' usual limit: P rows when the pan
goes up, B rows when it goes down. In the next clip only the left macroblock column
moves that fast, too little of the picture to raise the limit, so B rows have to
stay inside it when they read a reference B. In the last one 16 references under a
tight VBV make each P evict a picture it still reads. A row that reads too early, or
a picture that has left the window, fails only some runs, more of them on busy CPUs,
so these are coded several times, four at once. The two CRF pans up have a key every
30 frames: the P frames just before one have no limit. Skips (exit 77) without
ffmpeg.
"""
import itertools, os, random, shlex, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 352, 288, 90
CELL = 6


def clip(path, step, rest, up):
    """a smooth texture moving `step` px a frame in the left 16 columns and `rest` in
    the others, under fresh noise: rows search half-pel positions far above their own,
    or far below when it moves up"""
    rng = random.Random(7)
    tall = H + step * N
    grid = [[rng.randrange(40, 216) for _ in range(W // CELL + 2)] for _ in range(tall // CELL + 2)]
    mix = lambda a, b, k: (a * (CELL - k) + b * k) // CELL
    wide = [[mix(row[x // CELL], row[x // CELL + 1], x % CELL) for x in range(W)] for row in grid]
    base = [[mix(a, b, y % CELL) for a, b in zip(wide[y // CELL], wide[y // CELL + 1])]
            for y in range(tall)]
    noise = [[rng.randrange(-14, 15) for _ in range(W + 997)] for _ in range(16)]
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F30:1 Ip A1:1 C420jpeg\n" % (W, H))
        for i in range(N):
            f.write(b"FRAME\n")
            for y in range(H):
                nz, k = noise[rng.randrange(16)], rng.randrange(997)
                t = i if up else N - 1 - i
                row = base[step * t + y][:16] + base[rest * t + y][16:]
                f.write(bytes(a + b for a, b in zip(row, nz[k:k + W])))
            f.write(b"\x80" * (W * H // 2))


def main():
    ff = shutil.which("ffmpeg")
    if not ff:
        print("threaded_recon: no ffmpeg, skipped")
        return 77
    bad = 0
    with tempfile.TemporaryDirectory(prefix="yah264-trecon-") as d:
        src = os.path.join(d, "s.y4m")
        rates = ("bitrate", "", ""), ("bitrate, VBV", "", "2000:4000"), ("CRF", "26", ""), ("capped CRF", "26", "2000:4000")
        full = ("bitrate, VBV, 16 references", "", "900:900"),
        for way, step, rest, bs, rows, presets, threads, runs, key, ref in (
                ("down", 18, 18, "37", rates, ("veryfast", "medium"), "248", 1, "", ""),
                ("down", 34, 34, "37", rates[2:3], ("superfast", "veryfast"), "48", 12, "", ""),
                ("up", 18, 18, "37", rates[2:3], ("superfast", "veryfast"), "48", 8, "30", ""),
                ("up", 34, 4, "7", rates[2:3], ("superfast", "veryfast", "medium"), "48", 8, "30", ""),
                ("up", 18, 18, "37", full, ("medium",), "248", 2, "", "16")):
            clip(src, step, rest, way == "up")
            for b, (name, crf, vbv), preset, t in itertools.product(bs, rows, presets, threads):
                env = {**os.environ, "RECONCMP_PRESET": preset, "RECONCMP_CRF": crf, "RECONCMP_VBV": vbv, "RECONCMP_BFRAMES": b,
                       "RECONCMP_KEYINT": key, "RECONCMP_REF": ref}

                def differs(k):
                    out, rec = os.path.join(d, f"o{k}.264"), os.path.join(d, f"r{k}.yuv")
                    subprocess.run(WRAP + [sys.argv[1], src, out, rec, str(N), t, "700"],
                                   check=True, env=env, stderr=subprocess.DEVNULL)
                    dec = subprocess.run([ff, "-v", "error", "-i", out, "-f", "rawvideo", "-pix_fmt",
                                          "yuv420p", "-"], check=True, stdout=subprocess.PIPE).stdout
                    with open(rec, "rb") as f:
                        return f.read() != dec or len(dec) != N * W * H * 3 // 2

                with ThreadPoolExecutor(4) as pool:
                    bad_runs = sum(pool.map(differs, range(runs)))
                bad += bad_runs
                print("  FAIL" if bad_runs else "  ok  ", f"{way} {step}/{rest}, {name}, {preset}, {b} B, {t} threads: {bad_runs} of {runs} runs differ")
    print("threaded_recon:", "FAIL" if bad else "PASS")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
