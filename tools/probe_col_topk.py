#!/usr/bin/env python3
"""ORDER BY col [, …] LIMIT k on a table of 6000+ rows (the column-copy
top-k of scan_col_topk) against sqlite3 and against minidb with
MINIDB_FILTER_SCAN=rows: integer, real and text columns (short ones, dates, with a common
start) without an index, computed terms,
many ties, NULLs, NULLS FIRST/LAST, DESC, OFFSET, a second ORDER BY
term or none, WHERE of numeric terms or of others, result aliases.
Outputs compared in order. Exit 1 on a difference.
usage: tools/probe_col_topk.py [--bin ./minidb] [--seed 1] [--queries 300]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--queries", type=int, default=300)
a = ap.parse_args()
r = random.Random(a.seed)
rows = []
for i in range(1, 6501):
    x = "NULL" if r.random() < 0.05 else str(r.randint(-50, 50))
    y = "NULL" if r.random() < 0.05 else repr(round(r.uniform(-10, 10), r.choice([0, 1, 3])))
    z = str(r.randint(0, 3))
    w = r.choice(["'a'", "'b'", "NULL", "3"])
    s = "NULL" if r.random() < 0.02 and a.seed % 2 else r.choice(["'open'", "'paid'", "'sent'", "'back'"])
    d = "'2024-%02d-%02d'" % (r.randint(1, 12), r.randint(1, 28))
    l = "'customer number %d'" % r.randint(0, 900)
    f = repr(r.choice([0.0, 0.5, 2.0, -3.5]) * r.randint(-2000, 2000) + 0.0)
    rows.append(f"({i}, {x}, {y}, {z}, {w}, {s}, {d}, {l}, {f})")
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, x INTEGER, y REAL, z INTEGER, w, s TEXT, d TEXT, l TEXT, f REAL);"]
for k in range(0, len(rows), 500):
    setup.append("INSERT INTO t VALUES " + ", ".join(rows[k:k + 500]) + ";")
qs = []
for _ in range(a.queries):
    col = r.choice(["x", "y", "z", "w", "s", "s", "d", "d", "l", "l", "f", "x * 2 + z", "f * z", "upper(l)", "-x"])
    d = r.choice(["", " DESC", " ASC", " NULLS FIRST", " DESC NULLS LAST", " DESC NULLS FIRST", " NULLS LAST"])
    order = f"{col}{d}" if r.random() < 0.7 else f"c1{d}"
    if r.random() < 0.6:
        order += ", " + r.choice(["id", "id DESC", "y", "x DESC", "d", "l DESC, id"])
    where = r.choice(["", "", f" WHERE z = {r.randint(0, 3)}", f" WHERE x > {r.randint(-50, 50)}",
                      f" WHERE y < {r.uniform(-10, 10):.2f} AND z <> 1", " WHERE w = 'a'", " WHERE s = 'open'", " WHERE l LIKE '%7%'", f" WHERE id > {r.randint(1, 6500)}", " WHERE d BETWEEN '2024-03-01' AND '2024-05-01' OR x = 3", " WHERE x + z = 9"])
    lim = f" LIMIT {r.choice([1, 3, 10, 50, 300])}" + (f" OFFSET {r.randint(0, 20)}" if r.random() < 0.3 else "")
    qs.append(f"SELECT id, {col} AS c1, x, y FROM t{where} ORDER BY {order}{lim};")
db = sqlite3.connect(":memory:")
for st in setup:
    db.execute(st)


def run(env):
    e = dict(os.environ)
    e.update(env)
    out = subprocess.run([a.bin, "--json"], input="\n".join(setup + qs) + "\n", capture_output=True, text=True, env=e)
    return out.stdout.splitlines()[len(setup):]


got, ref = run({}), run({"MINIDB_FILTER_SCAN": "rows"})
bad = 0
for q, g, rr in zip(qs, got, ref):
    want = [list(x) for x in db.execute(q.rstrip(";"))]
    gj = json.loads(g)
    want = [[0.0 if v == 0 and isinstance(v, float) else v for v in x] for x in want]
    if g != rr or gj.get("rows") != want:
        bad += 1
        if bad <= 5:
            print("DIFF", q, "\n  minidb", g[:300], "\n  rows  ", rr[:300], "\n  sqlite", want[:8])
print(f"{len(qs)} queries, {bad} differ")
sys.exit(1 if bad else 0)
