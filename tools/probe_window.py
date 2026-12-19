#!/usr/bin/env python3
"""Random window-function queries (row_number / rank / dense_rank with
PARTITION BY and ORDER BY, also over GROUP BY and FROM subqueries)
compared with SQLite. row_number() always orders by a unique key last,
so ties cannot make the answers differ; results are compared in the
outer ORDER BY's order.

usage: tools/probe_window.py [--bin ./minidb] [--seed 1] [--n 300]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=300)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    setup = ["CREATE TABLE t(id INTEGER PRIMARY KEY, g, a INTEGER, b TEXT, c REAL);"]
    gs = ["'x'", "'y'", "'z'", "NULL", "1", "2"]
    for i in range(1, 41):
        a = rng.choice(["NULL", str(rng.randint(-3, 5))])
        b = rng.choice(["NULL", "'p'", "'q'", "'P'", "'10'", "'9'"])
        c = rng.choice(["NULL", "1.5", "-2.0", "0.0", "3"])
        setup.append(f"INSERT INTO t VALUES ({i}, {rng.choice(gs)}, {a}, {b}, {c});")
    queries = []
    for _ in range(args.n):
        fn = rng.choice(["rank()", "dense_rank()", "row_number()"])
        part = rng.choice(["", "PARTITION BY g ", "PARTITION BY a % 2 ", "PARTITION BY b, g "])
        keys = rng.sample(["a", "b", "c", "g", "a DESC", "c DESC NULLS LAST", "b NULLS LAST"], rng.randint(1, 2))
        if fn == "row_number()":
            keys.append("id")
        over = f"OVER ({part}ORDER BY {', '.join(keys)})"
        kind = rng.random()
        if kind < 0.6:
            w = rng.choice(["", " WHERE a > 0", " WHERE b IS NOT NULL", " WHERE c < 2"])
            q = f"SELECT id, {fn} {over} AS w FROM t{w} ORDER BY id;"
        elif kind < 0.8:
            q = f"SELECT id, w FROM (SELECT id, g, a, b, c, {fn} {over} AS w FROM t) s WHERE w <= 3 ORDER BY w, id;"
        else:
            okey = rng.choice(["g", "count(*)", "sum(a)", "g DESC"])
            fn2 = rng.choice(["rank()", "dense_rank()"])
            q = (f"SELECT g, count(*), {fn2} OVER (ORDER BY {okey}) AS w FROM t GROUP BY g "
                 f"ORDER BY w, g;")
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
        if got.get("rows") != exp:
            bad += 1
            if bad <= 5:
                print("DIFF", q, "\n  minidb", str(got)[:240], "\n  sqlite", str(exp)[:240])
    print(f"queries {len(queries)} outputs {len(out)} bad {bad}")
    sys.exit(1 if bad or len(out) != len(queries) else 0)


if __name__ == "__main__":
    main()
