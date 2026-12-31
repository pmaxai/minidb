#!/usr/bin/env python3
"""Conditions that let a column have one value, or so it seems: `d = 2` finds
the texts '2' and '2.0' if the 2 is a number of a column or a CAST, so an
ORDER BY, GROUP BY or DISTINCT of d still counts (scanorder.c `where_fixes`).
Columns of every affinity with values that look like numbers, or not;
subqueries for each row of another table, joins, constants; against sqlite3.

  tools/probe_one_value.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N] [--show N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VALUES = ["2", "2.0", "'2'", "'2.0'", "' 2'", "'02'", "3", "'3'", "3.5", "'3.5'", "NULL", "'a'", "'A'", "1", "'1'", "'1.0'", "x'32'"]
COLUMNS = "irmsbe"
INDEXES = ["i", "r", "m", "s", "b", "e", "s, i", "b, id", "m, s", "e, s"]


def tables(r):
    many = r.choice([8, 30, 200])
    sql = []
    for t in "tu":
        rows = ["(" + ", ".join(r.choice(VALUES) for _ in COLUMNS) + ")" for _ in range(many if t == "t" else 6)]
        sql += [f"CREATE TABLE {t}(id INTEGER PRIMARY KEY, i INT, r REAL, m NUMERIC, s TEXT, b, e TEXT COLLATE NOCASE)", f"INSERT INTO {t}(i, r, m, s, b, e) VALUES {', '.join(rows)}"]
        sql += [f"CREATE INDEX {t}{k} ON {t}({r.choice(INDEXES)})" for k in range(r.choice([0, 1, 2]))]
    return sql


def query(r):
    x, y = r.choice(COLUMNS), r.choice(COLUMNS)
    cast = f"CAST({r.choice(['2', chr(39) + '2' + chr(39), '3'])} AS {r.choice(['INT', 'TEXT', 'REAL', 'NUMERIC'])})"
    key = r.choice([f"o.{y}", f"o.{y}", f"o.{y}", cast, r.choice(VALUES[:10])])
    eq = r.choice([f"t.{x} = {key}", f"{key} = t.{x}", f"t.{x} IN ({key})", f"t.{x} IS {key}", f"t.{x} = {key} AND t.{r.choice(COLUMNS)} IS NOT NULL", f"t.{x} BETWEEN {key} AND {key}"])
    z, d, k = r.choice([x, x, x, r.choice(COLUMNS)]), r.choice(["", " DESC"]), r.random()
    if k < 0.3:
        sub = f"SELECT quote(t.{z}) FROM t WHERE {eq} ORDER BY t.{z}{d}, t.id LIMIT 1"
    elif k < 0.45:
        sub = f"SELECT quote(t.{z}) || t.id FROM t WHERE {eq} ORDER BY t.{z}{d}, t.id DESC LIMIT 1 OFFSET 1"
    elif k < 0.55:
        sub = f"SELECT quote({r.choice(['min', 'max'])}(t.{z})) FROM t WHERE {eq}"
    elif k < 0.65:
        sub = f"SELECT count(DISTINCT t.{z}) FROM t WHERE {eq}"
    elif k < 0.75:
        sub = f"SELECT count(*) FROM (SELECT DISTINCT t.{z} FROM t WHERE {eq})"
    elif k < 0.85:
        sub = f"SELECT group_concat(n) FROM (SELECT count(*) AS n FROM t WHERE {eq} GROUP BY t.{z} ORDER BY t.{z}{d})"
    else:
        sub = f"SELECT group_concat(n) FROM (SELECT count(*) || t.{x} AS n FROM t WHERE {eq} GROUP BY t.{x}, t.{z} ORDER BY t.{x}{d}, t.{z})"
    if "o." in key:
        return r.choice([f"SELECT o.id, ({sub}) FROM u o ORDER BY o.id", f"SELECT o.id, quote(t.{z}), t.id FROM u o JOIN t ON {eq} ORDER BY o.id, t.{z}{d}, t.id"])
    return sub.replace(" LIMIT 1 OFFSET 1", "").replace(" LIMIT 1", r.choice(["", " LIMIT 3"]))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=100)
    p.add_argument("--queries", type=int, default=20)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--show", type=int, default=5)
    a = p.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = tables(r)
        queries = [query(r) for _ in range(a.queries)]
        db = sqlite3.connect(":memory:")
        for s in load:
            db.execute(s)
        want = [[list(x) for x in db.execute(q)] for q in queries]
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
