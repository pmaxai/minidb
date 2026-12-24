#!/usr/bin/env python3
"""The timed part of the benchmarks embed_query_<model>, with more digits than
tests/bench.py prints (it rounds to 0.1 ms): QUERIES new short texts, each as
`SELECT embed(text, model);`, sent together to a fresh process whose model is
loaded. The programs take turns, N times each; prints the best and the median
time per query in ms.

    python3 tools/embed_query_ab.py [-n N] [--queries Q] [--words W] [--models potion,minilm] NAME=BIN[,VAR=VALUE…] …

A program may come with environment variables, to compare methods:
    … main=/tmp/main/minidb this=./minidb printf=./minidb,MINIDB_VECTOR_TEXT=printf
"""
import argparse
import os
import statistics
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (its client and its texts)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-n", type=int, default=15)
    ap.add_argument("--queries", type=int, default=20)
    ap.add_argument("--words", type=int, default=6)
    ap.add_argument("--models", default="potion,minilm")
    ap.add_argument("programs", nargs="+")
    args = ap.parse_args()
    programs = []
    for spec in args.programs:
        name, _, rest = spec.partition("=")
        parts = rest.split(",")
        env = dict(os.environ)
        env.setdefault("MINIDB_MODELS", os.path.join(ROOT, "models"))
        for p in parts[1:]:
            k, _, v = p.partition("=")
            env[k] = v
        programs.append((name, parts[0], env))
    with tempfile.TemporaryDirectory() as work:
        for model in args.models.split(","):
            times = {name: [] for name, _, _ in programs}
            for rep in range(args.n):
                for name, binary, env in programs if rep % 2 == 0 else programs[::-1]:
                    e = bench.Engine(binary, None, env, work)
                    _, r = e.run([f"SELECT embed('warm up', {bench.sql_text(model)});"], 120)
                    bench.check_ok(r, "setup")
                    queries = bench.english_texts(args.queries, args.words, seed=11 + rep)
                    secs, res = e.run([f"SELECT embed({bench.sql_text(q)}, {bench.sql_text(model)});" for q in queries], 120)
                    bench.check_ok(res, "queries")
                    times[name].append(secs / len(queries) * 1e3)
                    e.close()
            for name, _, _ in programs:
                t = sorted(times[name])
                print(f"embed_query_{model:7s} {name:10s} best {t[0]:.4f}  median {statistics.median(t):.4f} ms per query "
                      f"({args.queries} queries, {args.n} runs)")


if __name__ == "__main__":
    main()
