#!/usr/bin/env python3
"""Where the time of the stage 8 hybrid query goes: builds a database file
with N fts5 documents and N random unit vectors (384 dims), then times, in
fresh processes (median of 3), the parts of the bench's hybrid query:
open, embed of the query text, vector top-50, keyword top-50, the outer
LEFT JOIN loop (with tiny constant CTEs), and the full query.
--warm first loads both tables (and the model) in each process and
subtracts that, as the benchmark measures queries on loaded tables.

usage: tools/hybrid_parts.py [--bin ./minidb] [--n 20000] [--queries 10] [--warm]"""
import argparse
import math
import os
import random
import struct
import subprocess
import sys
import tempfile
import time

FULL = ("WITH kw AS (SELECT id, row_number() OVER (ORDER BY s) AS r FROM (SELECT rowid AS id, rank AS s "
        "FROM docs_fts WHERE docs_fts MATCH '{q}' ORDER BY rank LIMIT 50)), mv AS (SELECT id, row_number() OVER "
        "(ORDER BY d) AS r FROM (SELECT id, vec_distance_cosine(emb, embed('{q}')) AS d FROM hdocs "
        "ORDER BY d LIMIT 50)) SELECT hdocs.id, coalesce(1.0 / (60 + kw.r), 0) + coalesce(1.0 / "
        "(60 + mv.r), 0) AS score FROM hdocs LEFT JOIN kw ON kw.id = hdocs.id LEFT JOIN mv ON "
        "mv.id = hdocs.id WHERE kw.id IS NOT NULL OR mv.id IS NOT NULL ORDER BY score DESC LIMIT 10;")
PARTS = [
    ("open", "SELECT 1;"),
    ("embed", "SELECT length(embed('{q}'));"),
    ("vector", "SELECT id, vec_distance_cosine(emb, embed('{q}')) AS d FROM hdocs ORDER BY d LIMIT 50;"),
    ("keyword", "SELECT rowid AS id, rank AS s FROM docs_fts WHERE docs_fts MATCH '{q}' ORDER BY rank LIMIT 50;"),
    ("outer", "WITH kw AS (SELECT 1 AS id, 1 AS r), mv AS (SELECT 2 AS id, 1 AS r) SELECT hdocs.id, "
              "coalesce(1.0 / (60 + kw.r), 0) + coalesce(1.0 / (60 + mv.r), 0) AS score FROM hdocs "
              "LEFT JOIN kw ON kw.id = hdocs.id LEFT JOIN mv ON mv.id = hdocs.id "
              "WHERE kw.id IS NOT NULL OR mv.id IS NOT NULL ORDER BY score DESC LIMIT 10;"),
    ("full", FULL),
]


def word(r):
    return "".join(r.choice("abcdefghijklmnopqrstuvwxyz") for _ in range(r.randint(3, 8)))


def run(binary, db, sql):
    t = time.perf_counter()
    out = subprocess.run([binary, db, "--json"], input=sql.encode(), capture_output=True)
    secs = time.perf_counter() - t
    if out.returncode != 0 or b'"ok": false' in out.stdout:
        sys.exit(f"failed: {out.stdout[-300:]!r} {out.stderr[-300:]!r}")
    return secs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=20000)
    ap.add_argument("--queries", type=int, default=10)
    ap.add_argument("--warm", action="store_true")
    args = ap.parse_args()
    binary = os.path.abspath(args.bin)
    r = random.Random(7)
    vocab = [word(r) for _ in range(3000)]
    weights = [1.0 / (i + 1) ** 1.1 for i in range(len(vocab))]
    work = tempfile.mkdtemp(prefix="hybrid_parts_")
    vpath, db = os.path.join(work, "v.f32"), os.path.join(work, "h.db")
    with open(vpath, "wb") as f:
        for _ in range(args.n):
            v = [r.gauss(0, 1) for _ in range(384)]
            s = math.sqrt(sum(x * x for x in v))
            f.write(struct.pack("<384f", *[x / s for x in v]))
    setup = ["CREATE VIRTUAL TABLE docs_fts USING fts5(body);"]
    for st in range(0, args.n, 500):
        setup.append("INSERT INTO docs_fts (rowid, body) VALUES " + ", ".join(
            f"({i + 1}, '{' '.join(r.choices(vocab, weights, k=r.randint(6, 16)))}')"
            for i in range(st, min(args.n, st + 500))) + ";")
    setup += ["CREATE TABLE hdocs (id INTEGER, emb VECTOR(384));",
              f"INSERT INTO hdocs (id, emb) SELECT n + 1, v FROM read_vectors('{vpath}', 384) WHERE n < {args.n};",
              "CREATE VECTOR INDEX hdocs_emb ON hdocs (emb) METRIC cosine;"]
    run(binary, db, "\n".join(setup) + "\n")
    qs = [r.choice(vocab[20:600]) for _ in range(args.queries)]
    print(f"{args.n} docs, {args.queries} queries per part, seconds (median of 3, one process each)")
    base = None
    warm = ("SELECT count(*) FROM hdocs WHERE emb IS NOT NULL;\n"
            "SELECT count(*) FROM docs_fts WHERE docs_fts MATCH 'zzzz';\nSELECT length(embed('warm'));\n"
            if args.warm else "")
    for name, tmpl in PARTS:
        sql = warm + "\n".join(tmpl.format(q=q) for q in qs) + "\n"
        secs = sorted(run(binary, db, sql) for _ in range(3))[1]
        if base is None:
            base = secs
            print(f"  {name:8s} {secs:.3f}")
        else:
            print(f"  {name:8s} {secs:.3f}  (minus open: {secs - base:.3f})")
    for fn in (vpath, db):
        os.remove(fn)
    os.rmdir(work)


if __name__ == "__main__":
    main()
