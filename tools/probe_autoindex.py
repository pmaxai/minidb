#!/usr/bin/env python3
"""Randomized joins against FROM subqueries and CTEs (statement temp
tables, which get automatic indexes in access.c) compared with SQLite.
Values mix integers, reals, numeric and other texts and NULLs; the temp
columns are function results (no affinity), column references (their
column's affinity) and CASTs, joined to INTEGER / TEXT / REAL / untyped
columns.

usage: tools/probe_autoindex.py [--bin ./minidb] [--seed 1] [--n 300]
Prints mismatches and a summary; exit 1 if any differ."""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def rand_val(rng):
    k = rng.random()
    if k < 0.45:
        return str(rng.randint(0, 40))
    if k < 0.6:
        return f"{rng.randint(0, 40)}.0"
    if k < 0.8:
        return f"'{rng.randint(0, 40)}'"
    if k < 0.9:
        return rng.choice(["'x'", "'5a'", "'7.0'", "' 3'"])
    return "NULL"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=300)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    setup = ["CREATE TABLE a(id INTEGER, x);", "CREATE TABLE b(i INTEGER, t TEXT, r REAL, z);"]
    for i in range(1, 121):
        setup.append(f"INSERT INTO a VALUES ({i}, {rand_val(rng)});")
    for i in range(1, 201):
        v = rand_val(rng)
        setup.append(f"INSERT INTO b VALUES ({v}, {v}, {v}, {v});")
    queries = []
    for _ in range(args.n):
        col = rng.choice(["b.i", "b.t", "b.r", "b.z"])
        expr = rng.choice(["coalesce(x, x)", "coalesce(x, x) + 0", "coalesce(id, 0) % 13", "coalesce(x, '1')",
                           "x", "id", "CAST(x AS TEXT)", "CAST(x AS INTEGER)", "CAST(x AS REAL)", "(x)"])
        lim = rng.randint(10, 120)
        sub = f"SELECT {expr} AS k, id FROM a WHERE id <= {lim}"
        join = rng.choice(["JOIN", "LEFT JOIN"])
        on = f"s.k = {col}" if rng.random() < 0.5 else f"{col} = s.k"
        if rng.random() < 0.5:
            q = f"SELECT b.rowid, s.id FROM b {join} ({sub}) s ON {on} ORDER BY 1, 2;"
        else:
            q = f"WITH s AS ({sub}) SELECT b.rowid, s.id FROM b {join} s ON {on} ORDER BY 1, 2;"
        queries.append(q)
    con = sqlite3.connect(":memory:")
    for s in setup:
        con.execute(s)
    out = subprocess.run([args.bin, "--json"], input="\n".join(setup + queries) + "\n", capture_output=True,
                         text=True).stdout.splitlines()[len(setup):]
    bad = 0
    for q, line in zip(queries, out):
        got = json.loads(line)
        exp = [list(r) for r in con.execute(q).fetchall()]
        if not got.get("ok") or got["rows"] != exp:
            bad += 1
            if bad <= 5:
                print("DIFF", q, "\n  minidb", str(got)[:300], "\n  sqlite", str(exp)[:300])
    print(f"queries {len(queries)} outputs {len(out)} bad {bad}")
    sys.exit(1 if bad or len(out) != len(queries) else 0)


if __name__ == "__main__":
    main()
