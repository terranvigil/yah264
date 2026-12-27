#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""threaded_recon_check.py - threaded encodes decode to the encoder's own
reconstruction.

    python3 tests/threaded_recon_check.py path/to/tools/reconcmp/reconcmp

--dump-recon forces the serial path, so the tests built on it never see the
overlapped rows of a frame pool. A textured pan down is coded on one encoder at
2, 4 and 8 threads, under a bitrate, a bitrate with a VBV, CRF and capped CRF, at
one reference (veryfast) and three (medium). Two more pans read farther below
their own row than the threads' usual limit: P rows when the pan goes up, B rows
when it goes down. A P row that reads too early fails only some runs, so the pan
up is coded 8 times, with a key every 30 frames: the P frames just before one have
no limit. The last pan up has 16 references under a tight VBV, so each P evicts a
picture it still reads. Skips (exit 77) without ffmpeg.
"""
import itertools, os, random, shlex, shutil, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 352, 288, 90
CELL = 6


def clip(path, step, up):
    """a smooth texture moving `step` px a frame, under fresh noise: rows search
    half-pel positions far above their own, or far below when it moves up"""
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
                f.write(bytes(a + b for a, b in zip(base[step * (i if up else N - 1 - i) + y], nz[k:k + W])))
            f.write(b"\x80" * (W * H // 2))


def main():
    ff = shutil.which("ffmpeg")
    if not ff:
        print("threaded_recon: no ffmpeg, skipped")
        return 77
    bad = 0
    with tempfile.TemporaryDirectory(prefix="yah264-trecon-") as d:
        src, out, rec = (os.path.join(d, n) for n in ("s.y4m", "o.264", "r.yuv"))
        rates = ("bitrate", "", ""), ("bitrate, VBV", "", "2000:4000"), ("CRF", "26", ""), ("capped CRF", "26", "2000:4000")
        full = ("bitrate, VBV, 16 references", "", "900:900"),
        for way, step, rows, presets, threads, runs, key, ref in (
                ("down", 18, rates, ("veryfast", "medium"), "248", 1, "", ""),
                ("down", 34, rates[2:3], ("superfast", "veryfast"), "48", 1, "", ""),
                ("up", 18, rates[2:3], ("superfast", "veryfast"), "48", 8, "30", ""),
                ("up", 18, full, ("medium",), "248", 2, "", "16")):
            clip(src, step, way == "up")
            for (name, crf, vbv), preset, t in itertools.product(rows, presets, threads):
                bad_runs = 0
                for _ in range(runs):
                    env = {**os.environ, "RECONCMP_PRESET": preset, "RECONCMP_CRF": crf, "RECONCMP_VBV": vbv,
                           "RECONCMP_KEYINT": key, "RECONCMP_REF": ref}
                    subprocess.run(WRAP + [sys.argv[1], src, out, rec, str(N), t, "700"],
                                   check=True, env=env, stderr=subprocess.DEVNULL)
                    dec = subprocess.run([ff, "-v", "error", "-i", out, "-f", "rawvideo", "-pix_fmt",
                                          "yuv420p", "-"], check=True, stdout=subprocess.PIPE).stdout
                    with open(rec, "rb") as f:
                        bad_runs += f.read() != dec or len(dec) != N * W * H * 3 // 2
                bad += bad_runs
                print("  FAIL" if bad_runs else "  ok  ", f"{way} {step}, {name}, {preset}, {t} threads: {bad_runs} of {runs} runs differ")
    print("threaded_recon:", "FAIL" if bad else "PASS")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
