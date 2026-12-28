#!/usr/bin/env python3
"""Random value and ranking window functions (lag, lead, first_value,
last_value, nth_value; bad offsets and argument counts) over 25 random
rows compared with SQLite; results compared in a total outer order.

usage: tools/probe_window_value.py [--bin B] [--seed S]   (run from the repository root)"""
import sqlite3, json, subprocess, random, sys

from probe_options import options

OPT = options()
random.seed(OPT.seed)
setup = ["CREATE TABLE t(a, b, c)"]
rows = []
for i in range(25):
    rows.append("(%s,%s,%s)" % (random.choice(["NULL", str(random.randint(0, 4))]), random.choice(["'x'", "'y'", "'z'", "NULL"]), random.randint(0, 9)))
setup.append("INSERT INTO t VALUES " + ",".join(rows))
qs = []
fns = ["lag(c)", "lead(c)", "lag(a, 2)", "lead(b, 3, 'd')", "lag(c, 1, a)", "lead(c, 0)", "lag(c, '2')", "lag(c, 2.0)", "lag(c, NULL)", "lag(c, 1.5)",
       "first_value(c)", "last_value(c)", "nth_value(c, 2)", "nth_value(b, 3)", "nth_value(c, '1')", "nth_value(c, 0)", "nth_value(c)", "lag()", "lag(c, 1, 2, 3)", "first_value(a || b)", "lead(c, -1)"]
for _ in range(500):
    f = random.choice(fns)
    part = random.choice(["", "PARTITION BY b ", "PARTITION BY a "])
    order = random.choice(["", "ORDER BY a", "ORDER BY a DESC", "ORDER BY a, c", "ORDER BY b NULLS LAST, c", "ORDER BY c, rowid"])
    if f.startswith(("lag", "lead", "first", "nth")) and order == "":
        order = "ORDER BY c, rowid"  # without ORDER BY the row order is unspecified
    qs.append(f"SELECT a, b, c, {f} OVER ({part}{order}) AS w FROM t ORDER BY b, a, c, rowid")
db = sqlite3.connect(":memory:")
for s in setup: db.execute(s)
out = subprocess.run(["./minidb", "--json"], input=(";\n".join(setup + qs) + ";\n").encode(), capture_output=True).stdout.decode().splitlines()
bad = 0; errs = 0
for i, q in enumerate(qs):
    got = json.loads(out[len(setup) + i])
    try:
        exp = [list(r) for r in db.execute(q).fetchall()]
    except Exception as e:
        exp = "ERR " + str(e)
    if isinstance(exp, str):
        errs += 1
        if got.get("ok"):
            bad += 1; print("ERR only sqlite", q, exp)
        continue
    if not got.get("ok") or got["rows"] != exp:
        bad += 1
        if bad < 4: print("DIFF", q, got.get("error"), "\n", got.get("rows"), "\n", exp)
print("queries", len(qs), "errors", errs, "bad", bad)
sys.exit(1 if bad else 0)
