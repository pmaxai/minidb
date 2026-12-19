#!/usr/bin/env python3
"""Checks the semi-join filter of joins (access.c access_plan_semi):
`FROM a LEFT JOIN b ON … LEFT JOIN c ON … WHERE b.x IS NOT NULL OR c.y IS
NOT NULL …` against sqlite3, on random tables whose columns have every
affinity and hold integers, integral and other reals, numeric-looking and
other text, blobs and NULLs. Level 0 is large enough (>= 256 rows) and the
others small enough for the filter to be considered.

usage: tools/probe_semi.py [--bin ./minidb] [--queries 300] [--seed 1]
Exit 1 if any result differs (compared as sorted row lists)."""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

TYPES = ["INTEGER", "REAL", "TEXT", "NUMERIC", "", "BLOB"]


def rand_value(rng):
    r = rng.random()
    if r < 0.35:
        return str(rng.randint(-3, 40))
    if r < 0.5:
        return "%d.0" % rng.randint(-3, 40)
    if r < 0.58:
        return "%.1f" % (rng.randint(-30, 400) / 10)
    if r < 0.7:
        return "'%d'" % rng.randint(-3, 40)
    if r < 0.75:
        return "'%d.0'" % rng.randint(0, 40)
    if r < 0.8:
        return "'x%d'" % rng.randint(0, 5)
    if r < 0.83:
        return "x'%02x'" % rng.randint(0, 40)
    if r < 0.86:
        return "9223372036854775807"
    return "NULL"


def table_sql(rng, name, nrows, numeric_only):
    t1, t2 = rng.choice(TYPES), rng.choice(TYPES)
    stmts = [f"CREATE TABLE {name} (k {t1}, v {t2}, w INTEGER);"]
    vals = []
    for i in range(nrows):
        if numeric_only:
            a = str(rng.randint(0, 400)) if rng.random() < 0.8 else ("%d.0" % rng.randint(0, 400))
        else:
            a = rand_value(rng)
        vals.append(f"({a}, {rand_value(rng)}, {i % 7})")
    stmts.append(f"INSERT INTO {name} VALUES " + ", ".join(vals) + ";")
    return stmts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--queries", type=int, default=300)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    bad = total = 0
    for round_ in range(a.queries // 20):
        setup = []
        setup += table_sql(rng, "a", rng.randint(256, 600), rng.random() < 0.5)
        setup += table_sql(rng, "b", rng.randint(1, 60), rng.random() < 0.5)
        setup += table_sql(rng, "c", rng.randint(1, 40), rng.random() < 0.5)
        queries = []
        for _ in range(20):
            on_b = rng.choice(["b.k = a.k", "a.k = b.k", "b.k = a.rowid", "b.v = a.k", "b.k = a.k AND b.w > 2",
                               "b.k = a.v", "b.k = a.w"])
            on_c = rng.choice(["c.k = a.k", "c.v = a.w", "a.rowid = c.k", "c.k = a.k AND c.v IS NOT NULL",
                               "c.k = a.v"])
            where = rng.choice(["b.k IS NOT NULL OR c.k IS NOT NULL", "b.v IS NOT NULL OR c.v NOTNULL",
                                "(b.k IS NOT NULL OR c.k IS NOT NULL) AND a.w < 5", "b.w IS NOT NULL",
                                "a.w < 3 AND c.k IS NOT NULL", "b.k IS NOT NULL OR a.w = 1"])
            src = rng.choice(["b", "(SELECT k, v, w FROM b ORDER BY w LIMIT 20) AS b",
                              "(SELECT k + 0 AS k, v, w FROM b) AS b"])
            join_b = rng.choice(["LEFT JOIN", "LEFT JOIN", "JOIN"])
            queries.append(f"SELECT a.rowid, typeof(a.k), b.w, typeof(b.k), c.rowid, typeof(c.v) FROM a {join_b} {src} ON {on_b} "
                           f"LEFT JOIN c ON {on_c} WHERE {where};")
        db = sqlite3.connect(":memory:")
        for s in setup:
            db.execute(s)
        out = subprocess.run([a.bin, "--json"], input="\n".join(setup + queries) + "\n",
                             capture_output=True, text=True).stdout.splitlines()[len(setup):]
        for q, line in zip(queries, out):
            total += 1
            want = sorted(json.dumps(list(r)) for r in db.execute(q))
            got = json.loads(line)
            if not got.get("ok"):
                bad += 1
                print("ERROR", q, line[:200])
                continue
            have = sorted(json.dumps(r) for r in got["rows"])
            if have != want:
                bad += 1
                if bad <= 5:
                    print("DIFF", q, f"\n  minidb {len(have)} rows, sqlite {len(want)} rows",
                          "\n  only minidb:", sorted(set(have) - set(want))[:5],
                          "\n  only sqlite:", sorted(set(want) - set(have))[:5])
    print(f"{total} queries, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
