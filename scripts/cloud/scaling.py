#!/usr/bin/env python3
# Copyright (c) 2026, the yah264 authors
# SPDX-License-Identifier: GPL-2.0-or-later
"""scaling.py - why a machine loses speed as threads are added.

Run it on each rented box after bootstrap.sh, then compare the boxes:

    CLOUD=1 scripts/cloud/scaling.py run            # writes scaling-<box>.json
    scripts/cloud/scaling.py report A.json [B.json]

Every cell runs the same frames at the same CRF, interleaved, so its time on N
vCPUs splits exactly into factors against one vCPU:

    N x wall(N) / wall(1) = instructions x CPI x clock x kernel x idle

  instr   more user instructions: spinning, or work that depends on threads
  CPI     more cycles per user instruction: cache, memory or cross-L3 traffic
  clock   a lower core clock with more cores busy
  kernel  a larger share of CPU time in the kernel: wakeups, page faults
  idle    cores waiting: wavefront stalls and serial stages

The counters run per CPU, which needs kernel.perf_event_paranoid=0. Counting
per task reprograms them at every context switch, which made threaded encodes
up to 19% slower on virtual machines and read as a lower clock.

1.00 means no loss. The A/A column runs one binary twice; read nothing smaller
than its spread. A separate profiled run per cell gives the pool's own idle
split. The profiler knobs need the dev_knobs build that bootstrap.sh makes.

Rows: N vCPUs = whole cores first, as campaign.sh pins them. "8split" is 8
vCPUs over two L3 domains, against the packed 8. "whole" is unpinned auto
threads. "gops" is whole with a short keyint, so several GOPs run at once.
"""
import argparse
import json
import os
import platform
import re
import shlex
import shutil
import statistics as st
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TREE = os.path.dirname(os.path.dirname(HERE))
SYS = os.environ.get("SCALING_SYSFS", "/sys/devices/system/cpu")
EVENTS = "instructions:u,cycles:u,duration_time"
FACTORS = ("instr", "CPI", "clock", "kernel", "idle")


def cpu_list(text):
    cpus = []
    for part in text.strip().split(","):
        a, _, b = part.partition("-")
        cpus += range(int(a), int(b or a) + 1)
    return cpus


def groups(rel):
    """the distinct CPU lists in one per-CPU sysfs file, lowest CPU first"""
    found = {}
    for c in range(os.cpu_count()):
        try:
            with open(f"{SYS}/cpu{c}/{rel}") as f:
                g = cpu_list(f.read())
        except OSError:
            continue
        found[min(g)] = g
    return [found[k] for k in sorted(found)]


def bootstrap():
    work = os.environ.get("CLOUD_WORK", os.path.join(TREE, "scratch/cloud"))
    ok = os.path.join(work, "bootstrap.ok")
    if not os.path.isfile(ok):
        return {}
    keys = ("Y264_BUILD8", "X264_ASM", "Y264_COMMIT", "Y264_SRC", "CPU_MODEL")
    script = f". {shlex.quote(ok)}; " + "; ".join(f'printf "%s\\n" "${{{k}:-}}"' for k in keys)
    out = subprocess.run(["bash", "-c", script], capture_output=True, text=True, check=True).stdout
    return dict(zip(keys, out.split("\n")))


def y4m_prefix(path, frames):
    """bytes of the header and the first `frames` frames, 8-bit 4:2:0"""
    with open(path, "rb") as f:
        head = f.readline()
    w, h = (int(re.search(rb" %c(\d+)" % c, head).group(1)) for c in b"WH")
    if b" C420p" in head.replace(b"C420paldv", b"") or (b" C" in head and b" C420" not in head):
        sys.exit(f"scaling: {path} is not 8-bit 4:2:0")
    one = 6 + w * h + 2 * ((w + 1) // 2) * ((h + 1) // 2)
    have = (os.path.getsize(path) - len(head)) // one
    n = min(frames, have)
    return len(head) + n * one, n


def pin(cpus):
    return ["taskset", "-c", ",".join(map(str, cpus))] if cpus else []


def perf_stat(cpus):
    return ["perf", "stat", "-x,", "-e", EVENTS] + (["-C", ",".join(map(str, cpus))] if cpus else ["-a"])


def encode(args, src, nbytes, enc, feed, tmp, env=None, perf=True):
    """one piped encode: wall, CPU and counters, plus stderr"""
    stats = tmp + ".perf"
    out = tmp + ".264"
    for f in (stats, out):
        if os.path.exists(f):
            os.remove(f)
    cmd = pin(enc) + (perf_stat(enc) + ["-o", stats, "--"] if perf else []) \
        + args + ["-o", out]
    with open(tmp + ".err", "wb") as err:
        feeder = subprocess.Popen(pin(feed) + ["head", "-c", str(nbytes), src],
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        t0 = time.perf_counter()
        p = subprocess.Popen(cmd, stdin=feeder.stdout, stdout=subprocess.DEVNULL, stderr=err,
                             env={**os.environ, **(env or {})})
        feeder.stdout.close()
        _, status, ru = os.wait4(p.pid, 0)
        wall = time.perf_counter() - t0
        p.returncode = os.waitstatus_to_exitcode(status)
        feeder.wait()
    with open(tmp + ".err", errors="replace") as f:
        text = f.read()
    if p.returncode or not os.path.exists(out) or not os.path.getsize(out):
        sys.exit(f"scaling: failed ({p.returncode}): {' '.join(cmd)}\n{text[-2000:]}")
    r = {"wall": wall, "cpu": ru.ru_utime + ru.ru_stime, "sys": ru.ru_stime,
         "user": ru.ru_utime, "faults": ru.ru_minflt, "switches": ru.ru_nvcsw + ru.ru_nivcsw,
         "rss": ru.ru_maxrss, "bytes": os.path.getsize(out)}
    if perf:
        with open(stats) as f:
            for line in f:
                c = line.split(",")
                if len(c) > 2 and re.match(r"[\d.]+$", c[0]):
                    r[c[2].strip().split(":")[0]] = float(c[0])
        r["wall"] = r.pop("duration_time") / 1e9            # without perf's own setup
    return r, text


def cells(n_cpu, smt, l3):
    order = [c for core in smt for c in core]
    room = len(order) - len(smt[0])          # the feeder keeps a whole core
    out = []
    for n in (1, 2, 4, 8, 16):
        if n <= room:
            enc = order[:n]
            used = {c for core in smt if set(core) & set(enc) for c in core}
            out.append((str(n), n, enc, [c for c in order if c not in used]))
    if len(l3) > 1 and room >= 8 and all(len(d) >= 4 for d in l3[:2]):
        enc = [c for d in l3[:2] for c in [x for core in smt for x in core if x in d][:4]]
        used = {c for core in smt if set(core) & set(enc) for c in core}
        out.append(("8split", 8, enc, [c for c in order if c not in used]))
    return out + [("whole", 0, [], []), ("gops", 0, [], [])]


def arms(row, n, y264, x264, crf, n_cpu, multi_l3, base=None):
    y = [y264, "--input-y4m", "-", "--preset", "medium", "--cabac", "--transform-8x8",
         "--crf", str(crf), "--no-progress"]
    x = [x264, "--demuxer", "y4m", "--preset", "medium", "--crf", str(crf), "--quiet", "-"]
    if row == "gops":
        y += ["--keyint", "50"]
        x[-1:-1] = ["--keyint", "50"]
    yt = y + (["--threads", str(n)] if n else [])
    xt = x[:-1] + ["--threads", str(n) if n else "auto", "-"]
    out = {"y264": (yt, None), "x264": (xt, None)}
    if row not in ("1", "2"):
        out["y264-aa"] = (yt, None)
    if base and row not in ("2", "4"):
        out["y264-base"] = ([base] + yt[1:], None)
    if row == "whole" and n_cpu >= 32:
        out["y264-32"] = (y + ["--threads", "32", "--lag-threads", "16"], None)
    if multi_l3 and row in ("16", "8split", "whole", "gops"):
        out["y264-nol3"] = (yt, {"Y264_L3_SCHED": "0"})
    if multi_l3 and row == "gops":
        out["y264-nobind"] = (yt, {"Y264_L3_SCHED": "14"})
        out["y264-nonarrow"] = (yt, {"Y264_L3_SCHED": "7"})     # narrow pools never bind
    return out


def pool_profile(text):
    """the largest pool's idle split, in % of its thread time"""
    best = {}
    for part in text.split("=== Y264_NTP_PROF (")[1:]:
        jobs = int(re.search(r"([\d]+) jobs", part).group(1))
        split = re.search(r"% of \d+ x lifetime: (.*)", part)
        if split and jobs > best.get("jobs", -1):
            best = {k: float(v) for k, v in re.findall(r"([\w-]+) ([\d.-]+)%", split.group(1))}
            best["pool-empty"] = float(re.search(r"\(([\d.]+)% of lifetime\)", part).group(1))
            best["jobs"] = jobs
            x = re.search(r"L3 domains (\d+) .*?: (\d+) of (\d+) row claims", part)
            if x:
                best["cross-L3 rows"] = 100 * int(x[2]) / max(1, int(x[3]))
    return best


def run(a):
    if platform.system() != "Linux" and "SCALING_SYSFS" not in os.environ:
        sys.exit("scaling: needs Linux (taskset, perf)")
    if os.environ.get("CLOUD") != "1":
        print("scaling: CLOUD is not 1. The kit runs, but nothing below is a speed number.")
    ok = bootstrap()
    y264 = a.y264 or os.path.join(ok.get("Y264_BUILD8", ""), "cli/y264")
    x264 = a.x264 or ok.get("X264_ASM", "")
    for b in [y264, x264] + ([a.base] if a.base else []):
        if not os.access(b, os.X_OK):
            sys.exit(f"scaling: no encoder at '{b}'; run bootstrap.sh, or pass --y264, --x264 or --base")
    smt, l3 = groups("topology/thread_siblings_list"), groups("cache/index3/shared_cpu_list")
    n_cpu = sum(map(len, smt))
    if not n_cpu:
        sys.exit("scaling: no CPU topology in sysfs")
    os.makedirs(a.work, exist_ok=True)
    tmp = os.path.join(a.work, "cell")
    use_perf = False
    if shutil.which("perf"):
        perf = subprocess.run(perf_stat([]) + ["true"], capture_output=True, text=True)
        use_perf = perf.returncode == 0 and "not" not in perf.stderr
    if not use_perf:
        print("scaling: no perf or no hardware counters (try: sudo sysctl kernel.perf_event_paranoid=0);"
              " instr, CPI and clock will be missing")
    corpus = os.path.join(ok.get("Y264_SRC") or TREE, "tests/corpus")
    clips = [c if os.path.isfile(c) else os.path.join(corpus, c + ".y4m") for c in a.clips.split()]
    missing = [c for c in clips if not os.path.isfile(c)]
    if missing:
        sys.exit("scaling: missing " + " ".join(missing) + "; see scripts/fetch_corpus.sh --res")

    plan = [c for c in cells(n_cpu, smt, l3) if not a.rows or c[0] in a.rows.split()]
    res = {"box": a.box, "cpu": ok.get("CPU_MODEL", ""), "commit": ok.get("Y264_COMMIT", ""),
           "timed": os.environ.get("CLOUD") == "1", "vcpus": n_cpu, "smt": len(smt[0]),
           "l3": l3, "crf": a.crf, "cells": []}
    path = a.out or f"scaling-{a.box}.json"
    print(f"{a.box}: {n_cpu} vCPUs, {len(smt[0])} per core, {len(l3)} L3 domain(s)")
    for row, n, enc, _ in plan:
        if n:
            hit = sum(bool(set(d) & set(enc)) for d in l3)
            print(f"  {row}: cpus {','.join(map(str, enc))}, {hit} L3 domain(s)")
    t0 = time.time()
    for clip in clips:
        nbytes, frames = y4m_prefix(clip, a.frames)
        name = os.path.basename(clip)[:-4]
        with open(clip, "rb") as f:                         # warm the page cache
            while f.read(1 << 24) and f.tell() < nbytes:
                pass
        for row, n, enc, feed in plan:
            todo = arms(row, n, y264, x264, a.crf, n_cpu, len(l3) > 1, a.base)
            got = {k: [] for k in todo}
            names = list(todo)
            for rep in range(min(a.reps, 3) if row in ("1", "2") else a.reps):
                for k in names[rep % len(names):] + names[:rep % len(names)]:
                    args, env = todo[k]
                    got[k].append(encode(args, clip, nbytes, enc, feed, tmp, env, use_perf)[0])
            _, text = encode(todo["y264"][0], clip, nbytes, enc, feed, tmp,
                             {"Y264_NTP_PROF": "1", "Y264_THREAD_PROF": "1"}, False)
            with open(os.path.join(a.work, f"prof-{a.box}-{name}-{row}.txt"), "w") as f:
                f.write(text)
            res["cells"].append({"clip": name, "frames": frames, "row": row, "n": n or n_cpu,
                                 "runs": got, "pool": pool_profile(text)})
            with open(path + ".part", "w") as f:            # a reclaimed box keeps its last cell
                json.dump(res, f)
            os.replace(path + ".part", path)
            print(f"  {time.time() - t0:6.0f} s  {name} {row}", flush=True)
    print(f"wrote {path}\n")
    report([res])


def med(runs, key):
    v = [r[key] for r in runs if key in r]
    return st.median(v) if v else None


def factors(runs, base, n):
    """how each factor grew against one vCPU"""
    m = {k: (med(runs, k), med(base, k)) for k in ("wall", "cpu", "user", "instructions", "cycles")}
    out = {"loss": n * m["wall"][0] / m["wall"][1],
           "kernel": (m["cpu"][0] / m["user"][0]) / (m["cpu"][1] / m["user"][1]),
           "idle": (n * m["wall"][0] / m["cpu"][0]) / (m["wall"][1] / m["cpu"][1])}
    if all(m["instructions"]) and all(m["cycles"]):
        cpi = [m["cycles"][i] / m["instructions"][i] for i in (0, 1)]
        sec = [m["user"][i] / m["cycles"][i] for i in (0, 1)]
        out.update(instr=m["instructions"][0] / m["instructions"][1], CPI=cpi[0] / cpi[1],
                   clock=sec[0] / sec[1])
    return out


def num(v, spec="7.2f"):
    return format(v, spec) if v is not None else " " * (int(spec.split(".")[0]) - 1) + "-"


def table(res):
    print(f"## {res['box']}: {res['cpu']}, {res['vcpus']} vCPUs, {len(res['l3'])} L3, yah264 {res['commit'][:9]}")
    if not res["timed"]:
        print("REHEARSAL: no number below is a speed number.")
    base = {c["clip"]: c for c in res["cells"] if c["row"] == "1"}
    print(f"{'clip':<18}{'row':<8}{'encoder':<13}{'wall s':>7}{'loss':>7}"
          + "".join(f"{f:>7}" for f in FACTORS) + f"{'sys%':>6}{'faults':>8}{'MB':>7}")
    for c in res["cells"]:
        for arm, runs in c["runs"].items():
            if arm == "y264-aa":
                continue
            b = base.get(c["clip"], {"runs": {}})["runs"]
            one = b.get(arm if arm in ("x264", "y264-base") else "y264")
            f = factors(runs, one, c["n"]) if one and c["row"] != "gops" else {}
            print(f"{c['clip'][:17]:<18}{c['row']:<8}{arm:<13}{med(runs, 'wall'):>7.2f}{num(f.get('loss'))}"
                  + "".join(num(f.get(k)) for k in FACTORS)
                  + f"{100 * med(runs, 'sys') / med(runs, 'cpu'):>6.1f}"
                  + num(med(runs, "faults"), "8.0f") + f"{med(runs, 'bytes') / 1e6:>7.2f}")
    print("\nyah264 wall over each arm's wall, median over clips (A/A = the noise; x264 is at the same CRF, not size matched)")
    rows = list(dict.fromkeys(c["row"] for c in res["cells"]))
    for row in rows:
        by = {}
        for c in (c for c in res["cells"] if c["row"] == row):
            y = c["runs"]["y264"]
            for arm, runs in c["runs"].items():
                if arm != "y264":
                    same = med(runs, "bytes") == med(y, "bytes")
                    by.setdefault(arm, []).append((med(y, "wall") / med(runs, "wall"), same))
        print(f"  {row:<8}" + "  ".join(
            f"{'A/A' if a == 'y264-aa' else a} {st.median(v for v, _ in q):.3f}"
            + (" (size differs)" if a != "x264" and not all(s for _, s in q) else "") for a, q in by.items()))
    keys = ("busy", "midrow", "idle-spin", "gate", "ramp", "tail", "nojob", "pool-empty", "cross-L3 rows")
    print("\npool time, % of the largest pool's threads, median over clips (pool-empty = share of wall)")
    print("  " + f"{'row':<8}" + "".join(f"{k:>14}" for k in keys))
    for row in rows:
        got = [c["pool"] for c in res["cells"] if c["row"] == row and c["pool"]]
        if got:
            print("  " + f"{row:<8}" + "".join(
                num(st.median(v) if (v := [g[k] for g in got if k in g]) else None, "14.1f") for k in keys))
    print()


def aa_noise(cells):
    """the largest A/A wall difference over some cells"""
    d = [abs(med(c["runs"]["y264-aa"], "wall") / med(c["runs"]["y264"], "wall") - 1)
         for c in cells if "y264-aa" in c["runs"]]
    return max(d) if d else None


def compare(a, b, arm):
    print(f"## {a['box']} over {b['box']}, {arm}, geometric mean over clips")
    print("time = wall ratio; the factors say how much more each one grew from one vCPU on the first box;"
          " A/A = the largest yah264 A/A difference on either box")
    index = {(c["clip"], c["row"]): c for c in b["cells"]}
    print(f"{'row':<8}{'clips':>6}{'time':>7}{'growth':>8}" + "".join(f"{f:>7}" for f in FACTORS) + f"{'A/A':>7}")
    base = [{c["clip"]: c["runs"][arm] for c in r["cells"] if c["row"] == "1"} for r in (a, b)]
    for row in dict.fromkeys(c["row"] for c in a["cells"]):
        t, used, g = [], [], {k: [] for k in ("loss",) + FACTORS}
        for c in (c for c in a["cells"] if c["row"] == row):
            d = index.get((c["clip"], row))
            if not d or c["frames"] != d["frames"]:
                continue
            used += [c, d]
            t.append(med(c["runs"][arm], "wall") / med(d["runs"][arm], "wall"))
            if row != "gops" and c["clip"] in base[0] and c["clip"] in base[1]:
                fa = factors(c["runs"][arm], base[0][c["clip"]], c["n"])
                fb = factors(d["runs"][arm], base[1][c["clip"]], d["n"])
                for k in g:
                    if k in fa and k in fb:
                        g[k].append(fa[k] / fb[k])
        if t:
            gm = {k: st.geometric_mean(v) if v else None for k, v in g.items()}
            print(f"{row:<8}{len(t):>6}{st.geometric_mean(t):>7.3f}{num(gm['loss'], '8.3f')}"
                  + "".join(num(gm[k], "7.3f") for k in FACTORS) + num(aa_noise(used), "7.3f"))
    print()


def report(files):
    for r in files:
        table(r)
    for r in files[1:]:
        for arm in ("y264", "x264"):
            compare(files[0], r, arm)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    s = p.add_subparsers(dest="cmd", required=True)
    r = s.add_parser("run")
    r.add_argument("--clips", default="riverbed_1080p sunflower_1080p bbb_2160p",
                   help="names in tests/corpus, or paths")
    r.add_argument("--frames", type=int, default=200, help="under 250, so each clip is one GOP")
    r.add_argument("--reps", type=int, default=5, help="1 and 2 vCPUs run at most 3")
    r.add_argument("--crf", type=float, default=23)
    r.add_argument("--rows", default="", help="a subset, e.g. '1 8 8split 16'")
    r.add_argument("--box", default=platform.node().split(".")[0], help="a name for the result")
    r.add_argument("--y264")
    r.add_argument("--x264")
    r.add_argument("--base", help="a second y264 build, run as arm y264-base at 1 vCPU and from 8 up")
    r.add_argument("--work", default="scaling-work")
    r.add_argument("--out")
    q = s.add_parser("report")
    q.add_argument("files", nargs="+")
    a = p.parse_args()
    if a.cmd == "run":
        run(a)
        return
    files = []
    for f in a.files:
        with open(f) as h:
            files.append(json.load(h))
        if any("user" not in r for c in files[-1]["cells"] for v in c["runs"].values() for r in v):
            sys.exit(f"scaling: {f} comes from an older scaling.py; run it again")
    report(files)


if __name__ == "__main__":
    main()
