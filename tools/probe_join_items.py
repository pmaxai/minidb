#!/usr/bin/env python3
"""LEFT and inner joins of two and three small tables with plain, partial and
expression indexes, conditions of all sorts in ON and WHERE, against sqlite3:
the rows, and their order without ORDER BY, which follows from the loops that
SQLite plans (joincost.c, joinitems.c) and from which LEFT JOINs it takes for
inner ones (joinplan.c `drops_nulls`). A few orders differ on purpose (a hash
table where SQLite scans again and again); more than 1% (and more than 4) count as a difference.

  tools/probe_join_items.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N] [--show N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLAIN = ["x)", "y)", "x, y)", "y, z)", "z)"]
PARTIAL = ["x) WHERE z = 1", "y) WHERE z = 1", "x, y) WHERE z > 0", "s) WHERE x IS NOT NULL", "y) WHERE x > 5"]
ITEMS = ["lower(s))", "x + y)", "s COLLATE NOCASE)", "lower(s), x)", "y, length(s))"]


def tables(r, names, kinds):
    many = r.choice([6, 25, 25, 60])
    sql = []
    for t in names:
        rows = [f"({r.choice(['NULL'] + [r.randrange(12) for _ in range(6)])}, {r.randrange(12)}, {r.randrange(4)}, '{r.choice('klmKL')}{r.randrange(6)}')" for _ in range(r.choice([many, many, 4]))]
        sql += [f"CREATE TABLE {t}(id INTEGER PRIMARY KEY, x INT, y INT, z INT, s TEXT)", f"INSERT INTO {t}(x, y, z, s) VALUES {', '.join(rows)}"]
        sql += [f"CREATE INDEX {t}{i} ON {t}({k}" for i, k in enumerate(r.sample(kinds, r.choice([0, 1, 1, 2])))]
    return sql


def query(r, names, items):
    column = lambda t: f"{t}.{r.choice(['x', 'x', 'y', 'id', 'z'])}"

    def on(u, v):
        k = r.random() if items else 0
        c = (f"{column(u)} {r.choice(['=', '=', '=', '=', '<', '>='])} {column(v)}" if k < 0.75 else f"lower({u}.s) = lower({v}.s)" if k < 0.82 else
             f"{u}.s = {v}.s COLLATE NOCASE" if k < 0.9 else f"{u}.x + {u}.y = {column(v)}")
        return c + r.choice(["", "", "", f" AND {column(v)} > {r.randrange(8)}"])

    def term(depth=0):
        t, k, m = r.choice(names), r.random(), r.randrange(12)
        if k < 0.2:
            return f"{column(t)} IS NOT NULL"
        if k < 0.3:
            return f"{column(t)} IS NULL"
        if k < 0.5:
            return f"{column(t)} {r.choice(['=', '<', '>=', '<>'])} {m}"
        if k < 0.6:
            return f"{t}.{r.choice(['z = 1', 'z = 1', 'z > 0', 'x > 5'])}"
        if k < 0.64:
            return f"{column(t)} IN ({m}, {r.randrange(12)})"
        if k < 0.68:
            return f"{column(t)} BETWEEN {m // 2} AND {m}"
        if k < 0.72:
            return f"coalesce({column(t)}, 3) > {m // 2}"
        if k < 0.76:
            return f"lower({t}.s) = 'k{m // 2}'" if items else f"{column(t)} + {column(r.choice(names))} > {m}"
        if k < 0.8:
            return f"NOT ({column(t)} = {m})"
        if k < 0.85:
            return f"{column('a')} <> {column('b')}"
        if depth > 1:
            return f"{column(t)} > {m // 2}"
        return f"({term(depth + 1)}{r.choice([' OR ', ' OR ', ' AND '])}{term(depth + 1)})"

    frm = f"a {r.choice(['JOIN', 'LEFT JOIN', 'LEFT JOIN'])} b ON {on('a', 'b')}"
    if "c" in names:
        frm += f" {r.choice(['JOIN', 'LEFT JOIN'])} c ON {on(r.choice('ab'), 'c')}"
    where = " AND ".join(term() for _ in range(r.choice([0, 1, 1, 2, 3])))
    what = r.choice([", ".join(t + ".id" for t in names), "a.x, b.x", "a.id, b.y", "*", "a.s, b.id"])
    return f"SELECT {what} FROM {frm}{' WHERE ' + where if where else ''}{r.choice(['', '', '', ' ORDER BY a.y', ' ORDER BY b.x DESC'])}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=60)
    p.add_argument("--queries", type=int, default=15)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--show", type=int, default=5)
    a = p.parse_args()
    total = differ = other = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        names = "abc" if r.random() < 0.3 else "ab"
        items = r.random() < 0.6
        load = tables(r, names, PLAIN + (PARTIAL + ITEMS if items else []))
        queries = [query(r, names, items) for _ in range(a.queries)]
        db = sqlite3.connect(":memory:")
        for s in load:
            db.execute(s)
        want = [[list(x) for x in db.execute(q)] for q in queries]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        got = [json.loads(x).get("rows", x) for x in out] + [None] * (len(queries) - len(out))
        for q, g, w in zip(queries, got, want):
            total += 1
            if g == w:
                continue
            same = isinstance(g, list) and sorted(map(repr, g)) == sorted(map(repr, w))
            other += same
            differ += not same
            if (not same and differ <= a.show) or other <= a.show:
                print(f"seed {seed}: {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(g)[:200]}\n  sqlite3 {str(w)[:200]}")
    print(f"{total} queries, {other} in another order, {differ + max(0, other - max(4, total // 100))} differ")


if __name__ == "__main__":
    main()
