#!/usr/bin/env python3
"""A bulk load that measures what the default vector index needs (vclusters.c,
MINIDB_CLUSTERS_PREPARED) must change no answer: the same script with the
switch on and off (0), one process each, the outputs compared byte for byte.

The script: the bench's clustered vectors loaded in one statement (30,000 or
more rows, so that the load makes the lists), searches without an index,
CREATE VECTOR INDEX (default method, or --method), searches at recall targets
0.95, 0.99 and 1 with and without filters and their EXPLAIN QUERY PLAN (the
lists and rows an approximate search expects to leave out: the estimate's
numbers), more rows, deletes, searches again, a second index (l2), DROP INDEX
and CREATE again. With --timed also prints what CREATE VECTOR INDEX took.

usage: tools/clusters_prepared_same.py [--bin ./minidb] [--rounds 3] [--rows 30000] [--method M] [--timed]
Exit 1 if an output differs."""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (vectors_file, read_vectors, vec_literal: the bench's data)


def script(r, rows, method, base, queries):
    using = f" USING {method}" if method else ""
    lit = lambda q: bench.vec_literal(q)
    out = ["CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR(384));",
           f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) WHERE n < {rows};"]
    out += [f"SELECT id FROM docs ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT 5;" for q in queries[:3]]
    out.append(f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine{using};")

    def searches(qs):
        s = []
        for target in ("0.95", "0.99", "1"):
            s.append(f"PRAGMA vector_recall = {target};")
            for q in qs:
                where = r.choice(["", "", " WHERE cat < 50", " WHERE cat = 7", " WHERE cat < 10"])
                k = r.choice([1, 10, 10, 50])
                sel = f"SELECT id, round(vec_distance_cosine(emb, {lit(q)}), 6) FROM docs{where} ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT {k};"
                s.append(sel)
                if r.random() < 0.3:
                    s.append("EXPLAIN QUERY PLAN " + sel)
        return s

    out += searches(r.sample(queries, 12))
    more = rows // r.choice([3, 10, 40])
    out.append(f"INSERT INTO docs (id, cat, emb) SELECT n + 5000000, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) WHERE n >= {rows} AND n < {rows + more};")
    out += searches(r.sample(queries, 6))
    out.append(f"DELETE FROM docs WHERE id % {r.choice([2, 7, 50])} = 1;")
    out += searches(r.sample(queries, 6))
    out.append("CREATE VECTOR INDEX docs_l2 ON docs (emb) METRIC l2;")
    out += [f"SELECT id FROM docs ORDER BY vec_distance_l2(emb, {lit(q)}) LIMIT 5;" for q in queries[:3]]
    out += ["DROP INDEX docs_emb;", f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine{using};"]
    out += searches(r.sample(queries, 6))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=30000)
    ap.add_argument("--method")
    ap.add_argument("--timed", action="store_true")
    a = ap.parse_args()
    S = bench.SIZES["full"]
    base = bench.vectors_file("base", S["vectors"], 1, 42)
    queries = bench.read_vectors(bench.vectors_file("queries", 200, 2, 42))
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        sql = script(random.Random(seed), a.rows, a.method, base, queries)
        outs = []
        for prepared in ("1", "0"):
            with tempfile.TemporaryDirectory() as d:
                env = dict(os.environ, MINIDB_CLUSTERS_PREPARED=prepared)
                if a.timed:
                    work = d
                    e = bench.Engine(os.path.abspath(a.bin), os.path.join(d, "v.db"), env, work)
                    k = next(i for i, s in enumerate(sql) if s.startswith("CREATE VECTOR INDEX"))
                    t_load, r1 = e.run(sql[:k], 1200)
                    t_build, r2 = e.run(sql[k:k + 1], 1200)
                    _, r3 = e.run(sql[k + 1:], 1200)
                    e.close()
                    print(f"seed {seed}, prepared {prepared}: load {t_load * 1e3:.0f} ms, CREATE VECTOR INDEX {t_build * 1e3:.1f} ms")
                    outs.append("\n".join(json.dumps(x) for x in r1 + r2 + r3))
                else:
                    p = subprocess.run([os.path.abspath(a.bin), "--json", os.path.join(d, "v.db")], input="\n".join(sql).encode(), capture_output=True, env=env)
                    if p.returncode != 0 or b"ERROR" in p.stderr or b"runtime error" in p.stderr:
                        sys.exit(f"seed {seed}, prepared {prepared}: exit {p.returncode}\n{p.stderr.decode()[-2000:]}")
                    outs.append(p.stdout.decode())
        total += len(sql)
        if outs[0] != outs[1]:
            bad += 1
            x, y = outs[0].splitlines(), outs[1].splitlines()
            i = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
            print(f"seed {seed}: line {i + 1} differs: {sql[i][:160] if i < len(sql) else ''}\n  on  {x[i][:300] if i < len(x) else ''}\n  off {y[i][:300] if i < len(y) else ''}")
        elif '"ok": false' in outs[0]:
            bad += 1
            print(f"seed {seed}: a statement failed: {[l for l in outs[0].splitlines() if 'false' in l][0][:300]}")
    print(f"{a.rounds} rounds, {total} statements, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
