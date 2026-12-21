#!/usr/bin/env python3
"""The speed rules of SPEC.md that compare two benchmarks of one run, checked
on the results of tests/bench.py as appended to a CSV file (--csv).

Takes the newest run in the file (or the one of --date) of each size and
prints each rule with its two numbers and PASS or FAIL. Rules whose
benchmarks are missing are skipped.

    python3 tools/spec_ratios.py [perf/results.csv] [--date "2026-12-21 21:41:49"]
"""
import argparse
import csv
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# (what SPEC says, faster benchmark, slower benchmark, factor): faster * factor <= slower
RULES = [
    ("stage 11: recall 0.95 at least 10x faster than exact", "vec1m_r95", "vec1m_exact", 10),
    ("stage 11: the same, filter keeps 10%", "vec1m_r95_f10", "vec1m_exact_f10", 10),
    ("stage 11: the same, filter keeps 1%", "vec1m_r95_f1", "vec1m_exact_f1", 10),
    ("stage 11: recall 0.95 at least 10x faster than a scan without index", "vec1m_r95", "vec1m_scan", 10),
    ("stage 11: recall 0.99 at least 3x faster than exact", "vec1m_r99", "vec1m_exact", 3),
    ("stage 11: the same, filter keeps 10%", "vec1m_r99_f10", "vec1m_exact_f10", 3),
    ("stage 11: the same, filter keeps 1%", "vec1m_r99_f1", "vec1m_exact_f1", 3),
    ("stage 11: filter keeping 0.1% at least as fast as none (0.95)", "vec1m_r95_f01", "vec1m_r95", 1),
    ("stage 11: the same at 0.99", "vec1m_r99_f01", "vec1m_r99", 1),
    ("stage 12: prepared lookups at least 2x faster than SQL text", "pk_lookup_prepared", "pk_lookup", 2),
]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", nargs="?", default=os.path.join(ROOT, "perf", "results.csv"))
    ap.add_argument("--date")
    a = ap.parse_args()
    rows = list(csv.DictReader(open(a.file)))
    for size in ("full", "quick"):
        runs = [r for r in rows if r["size"] == size and (not a.date or r["date"] == a.date)]
        if not runs:
            continue
        last = {}
        for r in runs:  # the newest result of each benchmark
            if r["status"] == "ok" and r["seconds"]:
                last[r["benchmark"]] = r
        print(f"{size} (newest results; machine {runs[-1]['cores']} cores, {runs[-1]['cpu']})")
        for what, fast, slow, factor in RULES:
            if fast not in last or slow not in last:
                continue
            f, s = float(last[fast]["seconds"]), float(last[slow]["seconds"])
            ok = f * factor <= s
            print(f"  {'PASS' if ok else 'FAIL'}  {what}: {fast} {f:.4f} s ({last[fast]['date'][:16]}), "
                  f"{slow} {s:.4f} s ({last[slow]['date'][:16]}): {s / f if f else 0:.1f}x")
        for name in ("server_lookup", "server_lookup_8", "server_commit_8"):  # these say it themselves
            if name in last:
                m = re.search(r"\(target [^)]*\)", last[name]["detail"])
                print(f"        {name}: {last[name]['detail']}" if m else "", end="\n" if m else "")


if __name__ == "__main__":
    main()
