#!/usr/bin/env python3
"""Cosine margins of the stage 7 vector checks.

Runs every test file in the given folders (default tests/stage7) with the
organizer's runner and prints, per file, the worst and average cosine
similarity of the `cos=` checks, then the overall worst and average. Use it
to see how much room an embed method (MINIDB_EMBED=...) leaves before the
0.99 / 0.995 limits.

    python3 tools/stage7_cos.py [--bin ./minidb] [paths ...]
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tests"))
import run  # noqa: E402  (the organizer's runner, read-only)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("paths", nargs="*", default=["tests/stage7"])
    args = ap.parse_args()
    files = run.find_tests(args.paths, False)
    allv = []
    for f in files:
        if not f.endswith(".test"):
            continue
        fr = run.FileRun(f, os.path.abspath(args.bin), 240, dict(os.environ))
        fr.run()
        vals = [w for _, w, _ in fr.cos]
        fails = sum(1 for r in fr.results if not r.passed)
        if vals:
            allv += vals
            print(f"{os.path.basename(f):28s} n={len(vals):3d} worst={min(vals):.5f} "
                  f"avg={sum(vals) / len(vals):.5f} fails={fails}")
    if allv:
        print(f"{'all':28s} n={len(allv):3d} worst={min(allv):.5f} avg={sum(allv) / len(allv):.5f}")


if __name__ == "__main__":
    main()
