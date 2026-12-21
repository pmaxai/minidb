#!/usr/bin/env python3
"""Compares builds on a noisy machine: runs them alternately, N times each,
and prints the median and the best time of each.

    python3 tools/ab.py [-n N] [--quick] --bench NAME[,NAME…] BIN BIN…    benchmarks of tests/bench.py
    python3 tools/ab.py [-n N] [--db PATH] --sql FILE BIN BIN…            whole processes reading FILE
"""
import argparse
import os
import re
import statistics
import subprocess
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-n", type=int, default=3)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--bench")
    ap.add_argument("--sql")
    ap.add_argument("--db")
    ap.add_argument("bins", nargs="+")
    args = ap.parse_args()
    if bool(args.bench) == bool(args.sql):
        ap.error("give --bench or --sql")
    times = {}
    for i in range(args.n):
        for b in args.bins if i % 2 == 0 else args.bins[::-1]:
            if args.sql:
                with open(args.sql) as f:
                    t = time.perf_counter()
                    subprocess.run([b, "--json"] + ([args.db] if args.db else []), stdin=f, stdout=subprocess.DEVNULL)
                    times.setdefault(os.path.basename(args.sql), {}).setdefault(b, []).append(time.perf_counter() - t)
                continue
            out = subprocess.run(["python3", os.path.join(ROOT, "tests", "bench.py"), "--bin", b, "--only", args.bench]
                                 + (["--quick"] if args.quick else []), capture_output=True, text=True).stdout
            for m in re.finditer(r"^\s+(\w+)\s+([\d.]+) s\s+(\w+)", out, re.M):
                times.setdefault(m[1], {}).setdefault(b, []).append(float(m[2]) if m[3] == "ok" else float("nan"))
    for name, per in times.items():
        print("%-22s" % name + "  ".join("%s %.4f (best %.4f)" % (os.path.basename(b), statistics.median(per[b]), min(per[b]))
                                         for b in args.bins if b in per))


main()
