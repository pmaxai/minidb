#!/usr/bin/env python3
"""Area statements: tests/bench.py with two methods in turn (MINIDB_STATEMENTS=serial and =parallel, or
--modes parallel,ahead), N times each; prints the median and the best time of every benchmark (4 digits,
from bench.py's --csv) and first / second.

    python3 tools/statements_ab.py [-n 3] [--modes A,B] [--reps R] [--quick] [--only NAME,…] [--skip NAME,…] [--min-us N] [--bin PROGRAM]

--reps R: through tools/bench_reps.py (every batch of plain queries R times, its median)."""
import argparse, csv, os, statistics, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=3)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--only")
    ap.add_argument("--skip")
    ap.add_argument("--min-us")
    ap.add_argument("--bin")
    ap.add_argument("--reps", type=int, default=0)
    ap.add_argument("--modes", default="serial,parallel")
    args = ap.parse_args()
    modes = args.modes.split(",")
    times, order = {}, []
    for i in range(args.n):
        for mode in modes if i % 2 == 0 else modes[::-1]:
            env = dict(os.environ, MINIDB_STATEMENTS=mode, BENCH_REPS=str(args.reps or 1))
            if args.min_us is not None:
                env["MINIDB_STATEMENTS_MIN_US"] = args.min_us
            with tempfile.TemporaryDirectory() as d:
                out = os.path.join(d, "r.csv")
                script = os.path.join(ROOT, "tools", "bench_reps.py") if args.reps else os.path.join(ROOT, "tests", "bench.py")
                cmd = ["python3", script, "--csv", out]
                for flag, v in (("--only", args.only), ("--skip", args.skip), ("--bin", args.bin)):
                    if v:
                        cmd += [flag, v]
                if args.quick:
                    cmd.append("--quick")
                subprocess.run(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                with open(out) as f:
                    for row in csv.DictReader(f):
                        name = row["benchmark"]
                        if name not in order:
                            order.append(name)
                        if row["status"] != "ok":
                            print(f"{name} ({mode}): {row['status']} {row['detail']}", file=sys.stderr)
                            continue
                        times.setdefault(name, {}).setdefault(mode, []).append(float(row["seconds"]))
    for name in order:
        by = times.get(name, {})
        if len(by) < 2:
            continue
        s, p = statistics.median(by[modes[0]]), statistics.median(by[modes[1]])
        print(f"{name:20} {modes[0]} {s:8.4f} (best {min(by[modes[0]]):.4f})  {modes[1]} {p:8.4f} (best {min(by[modes[1]]):.4f})"
              f"  x{s / p if p else 0:.2f}")


if __name__ == "__main__":
    main()
