#!/usr/bin/env python3
"""Area worker_wake: the first block of searches of a fresh process, method by method.

A search benchmark of tests/bench.py is one block of statements, and for vec_exact, vec1m_scan and keyword
it is the first block of its process: the table is loaded, the harness computes the truth (a pause for
the engine) and builds the statements, then the block is timed. This tool does the same with a pause of
--pause seconds, one process for each measurement, the methods in turn (--rounds times each, the order
turned round every time), through tests/bench.py's own Engine. It prints the block's time (median and
quartiles), the time of a second block right after it, and from the engine's trace how many of the first
run's statements the main thread ran itself (with two cores: half of them if the second thread began at
once, nearly all if it woke behind the main thread).

    python3 tools/worker_wake_ab.py [--bin ./minidb] [--methods kernel,apart,early] [--rounds 12]
                                    [--pause 1.5] [--queries 10] [--rows 200000] [--where " WHERE cat < 50"]

--rows above 200000 (up to 1000000) takes the rows from the vec1m benchmarks' file (vec1m_scan: --rows 1000000
--queries 50).
"""
import argparse
import os
import re
import shutil
import statistics
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--methods", default="kernel,apart,early")
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--pause", type=float, default=1.5)
    ap.add_argument("--queries", type=int, default=10)
    ap.add_argument("--rows", type=int, default=200000)
    ap.add_argument("--where", default="")
    args = ap.parse_args()
    methods = args.methods.split(",")
    big = args.rows > 200000 # (the files of the vec1m benchmarks)
    base = bench.vectors_file("scale", 1000000, 21, 42) if big else bench.vectors_file("base", 200000, 1, 42)
    queries = bench.read_vectors(bench.vectors_file("scale_queries" if big else "queries", 200, 22 if big else 2, 42))

    def q(v):
        return f"SELECT id FROM docs{args.where} ORDER BY vec_distance_cosine(emb, {bench.vec_literal(v)}) LIMIT 10;"

    res = {m: [] for m in methods}
    for i in range(args.rounds):
        k = i % len(methods)
        for m in methods[k:] + methods[:k] if (i // len(methods)) % 2 == 0 else (methods[k:] + methods[:k])[::-1]:
            d = tempfile.mkdtemp(prefix="wwab")
            env = dict(os.environ, MINIDB_WORKER_WAKE=m, MINIDB_STATEMENTS_TRACE="1")
            e = bench.Engine(args.bin, os.path.join(d, "a.db"), env, d)
            e.run(["CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR(384));",
                   f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors('{base}', 384) LIMIT {args.rows};"], 600)
            time.sleep(args.pause)
            first = e.run([q(v) for v in queries[:args.queries]], 60)[0]
            again = e.run([q(v) for v in queries[100:100 + args.queries]], 60)[0]
            e.close()
            with open(e.err_path) as f:
                own = re.search(r"the main thread ran \d+ of them itself, (\d+) of the first run's (\d+)", f.read())
            res[m].append((first * 1000, again * 1000, int(own.group(1)) if own else -1, int(own.group(2)) if own else -1))
            shutil.rmtree(d, ignore_errors=True)

    def quart(v):
        v = sorted(v)
        return statistics.median(v), v[len(v) // 4], v[(3 * len(v)) // 4]

    print(f"{args.rounds} processes each, {args.rows} rows, pause {args.pause} s, blocks of {args.queries} searches{args.where}; ms")
    for m in methods:
        a, b = quart([x[0] for x in res[m]]), quart([x[1] for x in res[m]])
        own = statistics.median(x[2] for x in res[m])
        jobs = statistics.median(x[3] for x in res[m])
        print(f"{m:8s} first block {a[0]:6.2f} (quartiles {a[1]:.2f} to {a[2]:.2f})   the next {b[0]:6.2f} ({b[1]:.2f} to {b[2]:.2f})   "
              f"the main thread ran {own:g} of the first run's {jobs:g}")
    for m in methods[1:]:
        print(f"first block, {methods[0]} / {m}: x{statistics.median(x[0] for x in res[methods[0]]) / statistics.median(x[0] for x in res[m]):.2f}")


if __name__ == "__main__":
    main()
