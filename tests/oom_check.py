#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""oom_check.py - an encode that runs out of memory fails cleanly.

    python3 tests/oom_check.py path/to/cli/y264

Encodes 1080p on 8 threads under falling address-space limits, so allocations
fail at open and in mid-encode. Each run must finish or exit non-zero, never
on a signal or a hang, and the encoder must say it was out of memory. Linux only: macOS doesn't
enforce the limit.
"""
import os, resource, subprocess, sys, tempfile

W, H, N = 1920, 1080, 12
MB = 1 << 20
LIMITS = [None] + [n * MB for n in range(3000, 200, -200)]


def clip(path):
    row = bytes((x * 7 + (x >> 4) * 31) & 255 for x in range(W + 256))
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F30:1 Ip A1:1 C420jpeg\n" % (W, H))
        for n in range(N):
            f.write(b"FRAME\n")
            f.write(b"".join(row[(y * 5 + n * 3) % 256:][:W] for y in range(H)))
            f.write(bytes([128]) * (W * H // 2))


def main():
    cli = os.path.abspath(sys.argv[1])
    bad = said = 0
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "s.y4m")
        clip(src)
        for lim in LIMITS:
            def limit():
                if lim:
                    resource.setrlimit(resource.RLIMIT_AS, (lim, lim))
            cmd = [cli, "--input-y4m", src, "--threads", "8", "--crf", "28", "--no-progress",
                   "-o", os.path.join(d, "o.264")]
            try:
                r = subprocess.run(cmd, preexec_fn=limit, capture_output=True, text=True, timeout=60)
                rc, err = r.returncode, r.stderr
            except subprocess.TimeoutExpired:
                rc, err = "hang", ""
            name = "%d MB" % (lim // MB) if lim else "no limit"
            ok = rc == 0 or (lim and rc != "hang" and rc > 0)
            said += "out of memory" in err
            ok = ok and "refused" not in err
            bad += not ok
            print("%s %-9s exit %s%s" % ("ok  " if ok else "FAIL", name, rc,
                                         "" if ok else "\n" + err[-600:]))
    if not said:
        print("FAIL no run said it was out of memory")
    return 1 if bad or not said else 0


sys.exit(main())
