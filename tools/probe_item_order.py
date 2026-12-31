#!/usr/bin/env python3
"""One small table with indexes on expressions, partial ones and such by another
collation, against sqlite3, the order of rows without ORDER BY included: which
index SQLite reads it by (joinitems.c, joinloops.c `partial_loops`), also for
the bare columns of aggregates, DISTINCT and the rows changed.

  tools/probe_item_order.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N]
"""
import argparse
import json
import os
import random
import re
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEXES = ["length(s))", "lower(s))", "x + y)", "x % 3)", "abs(x - 5))", "lower(s), x)", "y, length(s))", "x)", "s COLLATE NOCASE)", "x) WHERE y > 4", "y) WHERE x IS NOT NULL", "x, s) WHERE y > 4 AND x IS NOT NULL",
           "length(s) DESC)", "lower(s)) WHERE y > 4", "y)"]


def table(r, number):
    n = r.choice([2, 6, 25, 60])
    rows = [f"({i}, {r.choice(['NULL'] + [r.randrange(12) for _ in range(3)])}, {r.randrange(12)}, '{r.choice('klmKL')}{r.randrange(15)}')" for i in r.sample(range(1, n * 2 + 1), n)]
    key = [", PRIMARY KEY (id)", ", PRIMARY KEY (y, id)", ", PRIMARY KEY (id DESC)", ", PRIMARY KEY (y DESC, id)"][(number or 0) % 4]
    sql = ["CREATE TABLE a(id INTEGER PRIMARY KEY, x INT, y INT, s TEXT)" if number is None else f"CREATE TABLE a(id INTEGER, x INT, y INT, s TEXT{key}) WITHOUT ROWID", "INSERT INTO a(id, x, y, s) VALUES " + ", ".join(rows)]
    return sql + [f"CREATE INDEX a{i} ON a({k}" for i, k in enumerate(r.sample(INDEXES, r.choice([1, 1, 2, 2, 3])))], n


def term(r, n):
    k = r.randrange(12)
    s = f"'{r.choice('klm')}{r.randrange(15)}'"
    return r.choice([
        f"x {r.choice(['=', '<', '>', '>='])} {k}", f"y {r.choice(['=', '<', '>', '<='])} {k}", f"x IN ({k}, {r.randrange(12)})", f"y BETWEEN {k // 2} AND {k // 2 + r.randrange(6)}",
        "s LIKE 'k%'", f"s > {s}", f"id > {r.randrange(n + 1)}", "x IS NULL", "x IS NOT NULL", f"(x = {k} OR y = {r.randrange(12)})", f"s = {s}", f"length(s) > {r.choice([1, 2])}",
        f"length(s) = {r.choice([2, 3])}", f"lower(s) = {s}", f"lower(s) > {s}", f"lower(s) IN ({s}, 'k1', 'l2')", f"x + y > {k + 4}", f"x + y = {k + 4}", f"x + y BETWEEN {k} AND {k + 6}", f"x % 3 = {k % 3}",
        f"abs(x - 5) < {k % 6 + 1}", "y > 4", "y > 4", "x IS NOT NULL", f"s = {s} COLLATE NOCASE", f"s COLLATE NOCASE > {s}"])


def query(r, n):
    w = " AND ".join(term(r, n) for _ in range(r.choice([0, 1, 1, 2, 3])))
    w = f" WHERE {w}" if w else ""
    if r.random() < 0.06:
        return r.choice([f"UPDATE a SET y = (y + 1) % 12{w} RETURNING id, y", f"DELETE FROM a{w or ' WHERE x = 3'} RETURNING id"])
    if r.random() < 0.25:
        return "SELECT " + r.choice([f"count(*), x FROM a{w}", f"max(y), id FROM a{w}", f"min(s), y FROM a{w}", f"max(x + y), id FROM a{w}", f"min(length(s)), id FROM a{w}", f"y, count(*), group_concat(id) FROM a{w} GROUP BY y",
                                     f"lower(s), group_concat(id) FROM a{w} GROUP BY lower(s)", f"length(s), count(*), x FROM a{w} GROUP BY 1", f"group_concat(s) FROM a{w}"])
    what = r.choice(["*", "id", "x", "x, y", "id, s", "y, s", "s", "DISTINCT x", "DISTINCT y, x", "lower(s)", "x + y", "DISTINCT x % 3", "length(s), id", "DISTINCT length(s)", "x, s", "lower(s), x"])
    end = r.choice(["", "", "", " LIMIT 5", " LIMIT 4 OFFSET 2", " ORDER BY y", " ORDER BY x DESC LIMIT 6", " ORDER BY lower(s)", " ORDER BY x + y DESC", " ORDER BY length(s) DESC LIMIT 5", " ORDER BY x % 3", " ORDER BY length(s), id DESC"])
    if what.startswith("DISTINCT") and " ORDER BY" in end:
        end = ""
    return f"SELECT {what} FROM a{w}{end}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=60)
    p.add_argument("--queries", type=int, default=20)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--show", type=int, default=5)
    p.add_argument("--norowid", action="store_true", help="WITHOUT ROWID (2 of 10,000 differ)")
    a = p.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load, n = table(r, seed if a.norowid else None)
        queries = [query(r, n) for _ in range(a.queries)]
        named = lambda q, by: re.sub(r"\b(FROM|UPDATE) a\b", rf"\1 a {by}", q)
        queries += [named(query(r, n), r.choice(["NOT INDEXED", "INDEXED BY a0", "INDEXED BY a0"])) for _ in range(a.queries // 5)]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load:
            db.execute(s)
        want, asked = [], []
        for q in queries:
            try:
                want.append([list(x) for x in db.execute(q).fetchall()])
                asked.append(q)
            except sqlite3.Error: # (no query solution: a partial index)
                pass
        queries = asked
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        got = [json.loads(x).get("rows", x) for x in out] + [None] * (len(queries) - len(out))
        for q, g, w in zip(queries, got, want):
            total += 1
            if g != w:
                differ += 1
                if differ <= a.show:
                    print(f"seed {seed}: {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(g)[:200]}\n  sqlite3 {str(w)[:200]}")
    print(f"{total} queries, {differ} differ")


if __name__ == "__main__":
    main()
