#!/usr/bin/env python3
"""Vector index methods compared in ONE process on the bench's 1M data
(tests/bench.py vec1m: clustered 384-d vectors, columns cat = n % 100,
sub = n % 1000): the table is loaded once, then for each round and method
the index is dropped and made again (USING method) and the same queries
run at each recall target, with and without the bench's filters. Prints
the median microseconds per query and the recall against an exact answer
(flat scan at recall 1, computed once).

    python3 tools/vq.py [--bin ./minidb] [--rows 1000000] [--queries 50]
                        [--rounds 3] [--methods ivf_est,ivf] [--targets 0.95,0.99,1]
                        [--filters ,_f10,_f1,_f01]

The data files come from tests/bench.py (run it once with vec1m first).
"""
import argparse
import os
import statistics
import struct
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (Engine, vectors_file, vec_literal)

FILTERS = {"": "", "_f10": " WHERE cat < 10", "_f1": " WHERE cat = 7", "_f01": " WHERE sub = 7"}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rows", type=int, default=1000000)
    ap.add_argument("--queries", type=int, default=50)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--methods", default="ivf_est")
    ap.add_argument("--targets", default="0.95,0.99,1")
    ap.add_argument("--filters", default=",_f10,_f1,_f01")
    a = ap.parse_args()
    base = bench.vectors_file("scale", 1000000, 21, 42)
    qfile = bench.vectors_file("scale_queries", 200, 22, 42)
    with open(qfile, "rb") as f:
        data = f.read()
    qs = [struct.unpack_from("<384f", data, i * 384 * 4) for i in range(min(a.queries, 200))]
    work = tempfile.mkdtemp(prefix="vq-")
    e = bench.Engine(a.bin, None, dict(os.environ), work)
    secs, r = e.run(["CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(384));",
                     "INSERT INTO docs (id, cat, sub, emb) SELECT n, n % 100, n % 1000, v FROM "
                     f"read_vectors('{base}', 384) LIMIT {a.rows};"], 600)
    if not all(x.get("ok") for x in r):
        sys.exit(f"setup failed: {r}")
    print(f"load {a.rows} rows: {secs:.2f} s", flush=True)
    filters = a.filters.split(",")

    def queries(where):
        return [f"SELECT id FROM docs{where} ORDER BY vec_distance_cosine(emb, {bench.vec_literal(q)}) LIMIT 10;"
                for q in qs]

    # exact answers: no index, recall 1
    truth = {}
    for f in filters:
        _, r = e.run(["PRAGMA vector_recall = 1;"] + queries(FILTERS[f]), 3600)
        truth[f] = [set(row[0] for row in x["rows"]) for x in r[1:]]
    times = {}
    recall = {}
    for rnd in range(a.rounds):
        for m in a.methods.split(","):
            e.run(["DROP INDEX IF EXISTS docs_emb;"], 60)
            secs, r = e.run([f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine USING {m};"], 3600)
            if not r[0].get("ok"):
                sys.exit(f"{m}: {r[0]}")
            times.setdefault((m, "build", ""), []).append(secs * 1e6)
            e.run(queries("")[:5], 600)  # (first searches set up caches: not timed)
            for t in a.targets.split(","):
                for f in filters:
                    e.run([f"PRAGMA vector_recall = {t};"], 60)
                    secs, r = e.run(queries(FILTERS[f]), 3600)
                    times.setdefault((m, t, f), []).append(secs * 1e6 / len(qs))
                    got = sum(len(set(row[0] for row in x["rows"]) & truth[f][i]) for i, x in enumerate(r))
                    want = sum(len(s) for s in truth[f])
                    recall[(m, t, f)] = got / want if want else 1.0
        print(f"round {rnd + 1} done", flush=True)
    e.p.stdin.close()  # (the program prints MINIDB_VTIME's numbers as it ends)
    e.p.wait(timeout=60)
    for line in open(e.err_path, errors="replace"):
        if line.startswith("vtime"):
            print(line.rstrip())
    print(f"{'method':12} {'target':6} {'filter':6} {'us/query':>9}  recall   (median of {a.rounds}; all)")
    for (m, t, f), v in sorted(times.items()):
        if t == "build":
            print(f"{m:12} build         {statistics.median(v) / 1e6:9.2f} s")
            continue
        print(f"{m:12} {t:6} {f or '-':6} {statistics.median(v):9.0f}  {recall[(m, t, f)]:.4f}  "
              + " ".join(f"{x:.0f}" for x in v))


if __name__ == "__main__":
    main()
