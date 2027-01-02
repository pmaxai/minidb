#!/usr/bin/env python3
"""Two methods of one area (SPEC "Alternatives") on a noisy machine: tests/bench.py with MINIDB_<AREA>=A
and =B in turn, N times each (an even N: both orders equally often); prints the median and the best
time of every benchmark and A / B.

    python3 tools/method_ab.py AREA A B [-n 4] [--quick] [--only NAME,…] [--skip NAME,…] [--bin PROGRAM] [--fresh-truth]

--fresh-truth: the truth of the vector benchmarks is computed anew in every run, as in a run with data
nobody has seen (tests/bench.py keeps it in files otherwise). The engine then has nothing to do for 0.3 to
58 s before each of those parts, with another process busy, instead of the 4 to 40 ms the harness needs to
build the statements: the first block of a process takes up to twice as long that way (area worker_wake)."""
import argparse, csv, glob, os, statistics, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("area")
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("-n", type=int, default=4)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--only")
    ap.add_argument("--skip")
    ap.add_argument("--bin")
    ap.add_argument("--fresh-truth", action="store_true")
    args = ap.parse_args()
    modes = [args.a, args.b]
    times, order = {}, []
    for i in range(args.n):
        for mode in modes if i % 2 == 0 else modes[::-1]:
            env = dict(os.environ)
            env["MINIDB_" + args.area.upper()] = mode
            if args.fresh_truth: # (tests/bench.py: DATA_ROOT, truth())
                for f in glob.glob(os.path.join(tempfile.gettempdir(), "minidb-bench-data", "truth_*.json")):
                    os.remove(f)
            with tempfile.TemporaryDirectory() as d:
                out = os.path.join(d, "r.csv")
                cmd = ["python3", os.path.join(ROOT, "tests", "bench.py"), "--csv", out]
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
        a, b = statistics.median(by[modes[0]]), statistics.median(by[modes[1]])
        print(f"{name:20} {modes[0]} {a:8.4f} (best {min(by[modes[0]]):.4f})  {modes[1]} {b:8.4f} (best {min(by[modes[1]]):.4f})"
              f"  x{a / b if b else 0:.2f}")


if __name__ == "__main__":
    main()
