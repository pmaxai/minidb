#!/usr/bin/env python3
"""In-process timing of the bench's vector searches, alternated between
binaries: each binary gets one ./minidb --json process with the bench's
200k x 384 vectors (tests/bench.py data, same seed) and the ivf index;
then every round runs each part once per binary, and the medians are
printed with the recall of the last round.

Parts: exact (no index: run before the index is built, once per round
on a second table without an index), index, filter50 (cat < 50),
filter1 (cat = 7). --plan prints EXPLAIN QUERY PLAN of one query per
part for the first binary.

usage: tools/vec_parts.py [--bin ./minidb[,/tmp/before/minidb]] [--rounds 5]
                          [--parts index,filter1] [--plan]"""
import argparse
import os
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "tests"))
import bench as B  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--parts", default="")
    ap.add_argument("--plan", action="store_true")
    args = ap.parse_args()
    bins = [os.path.abspath(b) for b in args.bin.split(",")]
    n = 200_000
    base = B.vectors_file("base", n, 1, 42)
    qfile = B.vectors_file("queries", 200, 2, 42)
    queries = B.read_vectors(qfile)
    parts = {
        "exact": ("plain", 10, 0, ""),
        "index": ("docs", 100, 0, ""),
        "filter50": ("docs", 50, 1, " WHERE cat < 50"),
        "filter1": ("docs", 50, 2, " WHERE cat = 7"),
    }
    if args.parts:
        parts = {k: v for k, v in parts.items() if k in args.parts.split(",")}
    stmts, truths = {}, {}
    for name, (table, count, filt, where) in parts.items():
        stmts[name] = [f"SELECT id FROM {table}{where} ORDER BY vec_distance_cosine(emb, {B.vec_literal(q)}) LIMIT 10;"
                       for q in queries[:count]]
        truths[name] = B.truth(base, n, qfile, count, 10, filt)
    work = tempfile.mkdtemp(prefix="vec_parts_")
    setup = [f"CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR({B.DIMS}));",
             f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({B.sql_text(base)}, {B.DIMS});",
             f"CREATE TABLE plain (id INTEGER, cat INTEGER, emb VECTOR({B.DIMS}));",
             "INSERT INTO plain SELECT * FROM docs;",
             "CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;"]
    engines = []
    for i, b in enumerate(bins):
        e = B.Engine(b, os.path.join(work, f"v{i}.db"), dict(os.environ), work)
        _, res = e.run(setup, 3000)
        B.check_ok(res, "setup")
        if args.plan and i == 0:
            for name in parts:
                _, res = e.run(["EXPLAIN QUERY PLAN " + stmts[name][0]], 60)
                print(name, [r[-1] for r in res[0]["rows"]])
        engines.append(e)
    times = {(i, k): [] for i in range(len(bins)) for k in parts}
    recall = {}
    for _ in range(args.rounds):
        for name in parts:
            for i, e in enumerate(engines):
                secs, res = e.run(stmts[name], 600)
                B.check_ok(res, name)
                times[(i, name)].append(secs)
                got = [{r[0] for r in x["rows"]} for x in res]
                recall[(i, name)] = sum(len(g & set(t)) / len(t) for g, t in zip(got, truths[name])) / len(got)
    for name in parts:
        line = f"{name:9s} ({len(stmts[name]):3d} queries)"
        for i in range(len(bins)):
            v = sorted(times[(i, name)])
            line += f"  [{i}] {v[len(v) // 2] * 1000:7.2f} ms recall {recall[(i, name)]:.3f}"
        print(line)
    for e in engines:
        e.close()


if __name__ == "__main__":
    main()
