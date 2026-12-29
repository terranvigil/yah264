#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""force_check.py - a forced B frame is coded as a B, or refused by number.

    python3 tests/force_check.py path/to/cli/y264

Each case must code every frame with the forced types, or exit non-zero and
name the frame it can't place. A refusal on the last frame loses no other frame.
"""
import json, os, re, subprocess, sys, tempfile

W, H, N = 64, 64, 40
MODES = [[], ["--b-adapt", "0"], ["--rc-lookahead", "0"], ["--b-adapt", "0", "--open-gop"]]
CASES = [
    # name, forces, refused frame per mode (None: must be coded)
    ("B on the fixed P slot", {1: "P", 4: "B"}, [None] * 4),
    ("P then two Bs", {6: "P", 7: "B", 8: "B"}, [None] * 4),
    ("B past --bframes", {5: "B", 6: "B", 7: "B", 8: "B"}, [8] * 4),
    ("B before a key", {19: "B", 20: "I"}, [19] * 4),
    ("B on the last frame", {39: "B"}, [39] * 4),
    ("B in a tail with no P", {38: "B"}, [None, 38, 38, 38]),
]


def main():
    cli, bad = os.path.abspath(sys.argv[1]), 0
    with tempfile.TemporaryDirectory() as d:
        src, qp, st = (os.path.join(d, n) for n in ("s.y4m", "q.txt", "f.json"))
        with open(src, "wb") as f:
            f.write(b"YUV4MPEG2 W%d H%d F30:1 Ip A1:1 C420jpeg\n" % (W, H))
            for n in range(N):
                f.write(b"FRAME\n" + bytes((x * 5 + y * 3 + n * 2) & 255 for y in range(H) for x in range(W)))
                f.write(bytes([128]) * (W * H // 2))
        for name, forces, refused in CASES:
            with open(qp, "w") as f:
                f.writelines("%d %s -1\n" % kv for kv in forces.items())
            for mode, no in zip(MODES, refused):
                last = no == N - 1 and not mode     # the threads hold frames then
                r = subprocess.run([cli, "--input-y4m", src, "--crf", "26", "--bframes", "3", "--no-scenecut",
                                    "--threads", "8" if last else "1", "--qpfile", qp, "--frame-stats", st, "--no-progress",
                                    *mode, "-o", os.path.join(d, "o.264")],
                                   capture_output=True, text=True, timeout=60)
                if no is None:
                    with open(st) as f:
                        got = {j["frame"]: j["type"] for j in map(json.loads, f)}
                    ok = r.returncode == 0 and len(got) == N and all(got[k] == t for k, t in forces.items())
                else:
                    ok = r.returncode > 0 and "frame %d cannot be coded as a B frame" % no in r.stderr
                    if last:
                        with open(os.path.join(d, "o.264"), "rb") as f:
                            ok &= len(re.findall(rb"\x00\x00\x01[\x01\x21\x41\x61\x65]", f.read())) == N
                bad += not ok
                print("%s %-22s %s%s" % ("ok  " if ok else "FAIL", name, " ".join(mode) or "defaults",
                                         "" if ok else "\n  exit %d %s" % (r.returncode, r.stderr[-300:])))
    return 1 if bad else 0


sys.exit(main())
