#!/usr/bin/env python3
"""One-table aggregates (no GROUP BY) must give SQLite's answers, with
and without the filter_scan column copies: random aggregate queries over
a 6000-row table with indexes, NULLs, integers, reals and a few texts and
blobs in the numeric columns, run by minidb (default and
MINIDB_FILTER_SCAN=rows) and sqlite3. Exit 1 if any answer differs.
Usage: tools/probe_colagg.py [--bin ./minidb] [--seed S] [--queries N]"""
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
ap.add_argument("--queries", type=int, default=400)
a = ap.parse_args()
rng = random.Random(a.seed)


def val(i):
    r = rng.random()
    if r < 0.08:
        return None
    if r < 0.10:
        return rng.choice(["'t%d'" % i, "x'0102'", "'12'", "'3.5'"])
    if r < 0.55:
        return str(rng.randint(-50, 1000))
    return repr(round(rng.uniform(-100, 1500), 3))


rows = []
for i in range(1, 6001):
    rows.append((i, val(i), val(i), str(i % 37), "'n%d'" % (i % 101)))
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b REAL, g INTEGER, s TEXT);"]
for k in range(0, len(rows), 500):
    part = rows[k:k + 500]
    setup.append("INSERT INTO t VALUES " + ", ".join("(%d, %s, %s, %s, %s)" % (r[0], r[1] or "NULL", r[2] or "NULL", r[3], r[4])
                                                    for r in part) + ";")
setup += ["CREATE INDEX t_a ON t (a);", "CREATE INDEX t_b ON t (b);", "CREATE INDEX t_g ON t (g);"]

AGGS = ["count(*)", "count(a)", "sum(a)", "total(b)", "avg(b)", "min(a)", "max(b)", "sum(g)", "min(g + a)",
        "max(a * 2)", "count(DISTINCT g)", "sum(DISTINCT a)", "avg(a + b)", "total(a) - sum(g)"]


def cond():
    col = rng.choice(["a", "b", "g"])
    x = rng.randint(-60, 1100)
    return rng.choice([f"{col} BETWEEN {x} AND {x + rng.randint(0, 300)}", f"{col} > {x}", f"{col} <= {x}",
                       f"{col} = {x % 37}", f"{col} IS NULL", f"{col} IS NOT NULL", f"{col} < {x} OR g = 3",
                       f"{col} >= {x} AND g < 20", f"{col} != {x}"])


qs = []
for _ in range(a.queries):
    sel = ", ".join(rng.sample(AGGS, rng.randint(1, 4)))
    w = "" if rng.random() < 0.15 else " WHERE " + cond()
    tail = rng.choice(["", "", " HAVING count(*) > 10", " LIMIT 1", " ORDER BY 1"])
    qs.append(f"SELECT {sel} FROM t{w}{tail};")

def run(env):
    e = dict(os.environ)
    e.update(env)
    out = subprocess.run([a.bin, "--json"], input="\n".join(setup + qs) + "\n", capture_output=True, text=True, env=e)
    return out.stdout.splitlines()[len(setup):]

got = run({})
ref = run({"MINIDB_FILTER_SCAN": "rows"})
db = sqlite3.connect(":memory:")
for st in setup:
    db.execute(st)


def close(x, y):
    if isinstance(y, bytes):
        return isinstance(x, dict) and x.get("blob", "").lower() == y.hex()
    if isinstance(x, float) or isinstance(y, float):
        if x is None or y is None:
            return x == y
        return abs(x - y) <= 1e-9 * max(1.0, abs(x))
    return x == y


bad = rows_bad = 0
for q, g, r in zip(qs, got, ref):
    if g != r:
        bad += 1
        rows_bad += 1
        if bad <= 5:
            print("ROWS-PATH DIFF", q, "\n  columns:", g[:200], "\n  rows:   ", r[:200])
        continue
    try:
        want = [list(x) for x in db.execute(q)]
    except sqlite3.Error as ex:
        if json.loads(g).get("ok"):
            bad += 1
            print("SQLITE ERROR", q, ex)
        continue
    gj = json.loads(g)
    rows_g = gj.get("rows")
    if rows_g is None or len(rows_g) != len(want) or not all(
            len(x) == len(y) and all(close(u, v) for u, v in zip(x, y)) for x, y in zip(rows_g, want)):
        bad += 1
        if bad <= 5:
            print("SQLITE DIFF", q, "\n  minidb:", g[:200], "\n  sqlite:", want)
print(f"{len(qs)} queries, {bad} differ ({rows_bad} from MINIDB_FILTER_SCAN=rows)")
sys.exit(1 if bad else 0)
