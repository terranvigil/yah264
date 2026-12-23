#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""threaded_recon_check.py - threaded encodes decode to the encoder's own
reconstruction.

    python3 tests/threaded_recon_check.py path/to/tools/reconcmp/reconcmp

--dump-recon forces the serial path, so the tests built on it never see the
overlapped rows of a frame pool. A textured pan is coded on one encoder at 2, 4
and 8 threads, under a bitrate, a bitrate with a VBV, CRF and capped CRF, at one
reference (veryfast) and three (medium). Skips (exit 77) without ffmpeg.
"""
import os, random, shlex, shutil, subprocess, sys, tempfile

WRAP = shlex.split(os.environ.get("YAH264_WRAP", ""))
W, H, N = 352, 288, 90
STEP, CELL = 18, 6


def clip(path):
    """a smooth texture moving down 18 px a frame, under fresh noise: rows
    search half-pel positions far above their own"""
    rng = random.Random(7)
    tall = H + STEP * N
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
                f.write(bytes(a + b for a, b in zip(base[STEP * (N - i) + y - STEP], nz[k:k + W])))
            f.write(b"\x80" * (W * H // 2))


def main():
    ff = shutil.which("ffmpeg")
    if not ff:
        print("threaded_recon: no ffmpeg, skipped")
        return 77
    bad = 0
    with tempfile.TemporaryDirectory(prefix="yah264-trecon-") as d:
        src, out, rec = (os.path.join(d, n) for n in ("s.y4m", "o.264", "r.yuv"))
        clip(src)
        for name, crf, vbv in (("bitrate", "", ""), ("bitrate, VBV", "", "2000:4000"),
                               ("CRF", "26", ""), ("capped CRF", "26", "2000:4000")):
            for preset in ("veryfast", "medium"):
                for t in ("2", "4", "8"):
                    env = {**os.environ, "RECONCMP_PRESET": preset, "RECONCMP_CRF": crf, "RECONCMP_VBV": vbv}
                    subprocess.run(WRAP + [sys.argv[1], src, out, rec, str(N), t, "700"],
                                   check=True, env=env, stderr=subprocess.DEVNULL)
                    dec = subprocess.run([ff, "-v", "error", "-i", out, "-f", "rawvideo", "-pix_fmt",
                                          "yuv420p", "-"], check=True, stdout=subprocess.PIPE).stdout
                    with open(rec, "rb") as f:
                        ok = f.read() == dec and len(dec) == N * W * H * 3 // 2
                    bad += not ok
                    print("  ok  " if ok else "  FAIL", f"{name}, {preset}, {t} threads")
    print("threaded_recon:", "FAIL" if bad else "PASS")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
