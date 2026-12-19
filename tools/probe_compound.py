#!/usr/bin/env python3
"""Random compound SELECTs (UNION [ALL] / INTERSECT / EXCEPT, with and
without ORDER BY / LIMIT, as scalar subqueries) compared with SQLite row
by row, in order. Rows with 1 vs 1.0 duplicates are avoided (which of two
equal values SQLite keeps is not modelled).

usage: tools/probe_compound.py [--bin ./minidb] [--seed 1] [--n 400]"""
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
    ap.add_argument("--n", type=int, default=400)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    setup = ["CREATE TABLE a(x, y);", "CREATE TABLE b(x, y);"]
    vals = ["NULL", "1", "2", "3", "-4", "2.5", "'b'", "'a'", "'B'", "x'01'"]
    for t in "ab":
        for _ in range(12):
            setup.append(f"INSERT INTO {t} VALUES ({rng.choice(vals)}, {rng.choice(vals)});")
    ops = ["UNION", "UNION ALL", "INTERSECT", "EXCEPT"]
    queries = []
    for _ in range(args.n):
        k = rng.randint(2, 4)
        cores = []
        for _ in range(k):
            t = rng.choice("ab")
            cols = rng.choice(["x, y", "y, x", "x, x", "y, 1"])
            w = rng.choice(["", f" WHERE x IS NOT {rng.choice(vals)}", " WHERE y > 1", ""])
            cores.append(f"SELECT {cols} FROM {t}{w}")
        q = cores[0]
        for c in cores[1:]:
            q += f" {rng.choice(ops)} {c}"
        tail = rng.choice(["", "", " ORDER BY 2", " ORDER BY 1 DESC", " LIMIT 3", " ORDER BY 2 LIMIT 4 OFFSET 1"])
        if rng.random() < 0.2:
            queries.append(f"SELECT ({q.replace(', ', ' + 0 * length(', 1).replace(' FROM', ') FROM', 1)}{tail});")
        else:
            queries.append(q + tail + ";")
    con = sqlite3.connect(":memory:")
    for s in setup:
        con.execute(s)
    out = subprocess.run([args.bin, "--json"], input="\n".join(setup + queries) + "\n", capture_output=True,
                         text=True).stdout.splitlines()[len(setup):]
    bad = errs = 0
    for q, line in zip(queries, out):
        got = json.loads(line)
        try:
            exp = [[(v.hex().upper() if isinstance(v, bytes) else v) for v in r] for r in con.execute(q).fetchall()]
        except sqlite3.Error:
            errs += 1
            continue
        rows = got.get("rows")
        if rows is not None:
            rows = [[(v["blob"] if isinstance(v, dict) and "blob" in v else v) for v in r] for r in rows]
        if rows != exp:
            bad += 1
            if bad <= 5:
                print("DIFF", q, "\n  minidb", str(got)[:240], "\n  sqlite", str(exp)[:240])
    print(f"queries {len(queries)} outputs {len(out)} sqlite errors {errs} bad {bad}")
    sys.exit(1 if bad or len(out) != len(queries) else 0)


if __name__ == "__main__":
    main()
