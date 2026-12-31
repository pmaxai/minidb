#!/usr/bin/env python3
"""Queries over a subquery, view or WITH table that has a LIMIT but no ORDER BY,
on tables of up to 60 rows with random indexes, against Python's sqlite3. SQLite
merges many of them with the query around (fold_limit.c), and then the columns
that that one reads say which index is walked, so which rows are the first
ones. Exit 1 on a difference.

    tools/probe_limit_subs.py [--bin B] [--seed S] [--rounds N] [--show N] [--nested]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEXES = ["p(name)", "p(n)", "p(n, name)", "p(price)", "p(name DESC)", "p(price) WHERE n > 1", "p(n, id)", "q(pid)", "q(v)", "q(v, pid)"]


def tables(r):
    n, m = r.choice([5, 20, 60]), r.choice([4, 30])
    rows = [f"({i}, '{r.choice('abcA')}{r.randrange(9)}', {r.randrange(50) / 2}, {r.randrange(5)})" for i in r.sample(range(1, 2 * n), n)]
    return ["CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, price REAL, n INT)", "CREATE TABLE q(pid INT, v INT, w TEXT)", "INSERT INTO p VALUES " + ", ".join(rows),
            "INSERT INTO q VALUES " + ", ".join(f"({r.randrange(1, 2 * n)}, {r.randrange(9)}, 'w{r.randrange(4)}')" for _ in range(m)),
            "CREATE VIEW five AS SELECT * FROM p LIMIT 5", "CREATE VIEW dear AS SELECT id, name, price * 2 AS d, n FROM p WHERE price > 5 LIMIT 7"] + [
        f"CREATE INDEX i{i} ON {x}" for i, x in enumerate(r.sample(INDEXES, r.choice([1, 2, 2, 3])))]


def inner(r, nested, level=0):
    k = r.random()
    if k < 0.2:
        return r.choice(["five", "dear"])
    if nested and k < 0.3 and level < 2:
        return f"(SELECT id, name, n FROM {inner(r, nested, level + 1)} x{r.choice(['', ' LIMIT 3', ' WHERE n > 0'])})"
    where = r.choice(["", "", "", " WHERE n > 1", " WHERE name > 'b'", " WHERE n = 2", " WHERE price < 20 AND n > 0"])
    cols = r.choice(["*", "id, name, n", "id, name, n, price AS d", "DISTINCT name, n, 1 AS id", "id, name, n, lower(name) AS low", "id, name, n, row_number() OVER () AS rn"])
    end = r.choice([" LIMIT 5"] * 6 + [" LIMIT 1", " LIMIT 100", " LIMIT 4 OFFSET 2", " ORDER BY price LIMIT 5", " LIMIT 2 + 2", ""])
    if r.random() < 0.15:
        return f"(SELECT p.id, p.name, v AS n FROM p JOIN q ON q.pid = p.id{end})"
    if r.random() < 0.1:
        return f"(SELECT id, name, n FROM p{where} UNION ALL SELECT pid, w, v FROM q{end})"
    return f"(SELECT {cols} FROM p{where}{end})"


def query(r, nested):
    s, k = inner(r, nested), r.random()
    cols = r.choice(["*", "name", "name", "id", "n", "id, name", "upper(name)", "n + 1, name", "1", "name, n", "(SELECT count(*) FROM q WHERE pid = x.id), name", "lower(name)"])
    if k < 0.6:
        return f"SELECT {cols} FROM {s} x{r.choice([''] * 6 + [' WHERE n > 1', ' LIMIT 3', ' ORDER BY name', ' ORDER BY n, name DESC', ' ORDER BY id'])}"
    if k < 0.7:
        return f"WITH w AS {s if s[0] == '(' else '(SELECT * FROM ' + s + ')'} SELECT {cols.replace('x.', 'w.')} FROM w"
    return r.choice([f"SELECT count(*), group_concat(name) FROM {s}", f"SELECT name FROM {s} UNION ALL SELECT 'x'", f"SELECT 'x' UNION ALL SELECT name FROM {s}", f"SELECT id, name FROM p WHERE id IN (SELECT id FROM {s}) ORDER BY 1",
                     f"SELECT (SELECT name FROM {s})", f"SELECT DISTINCT n FROM {s}", f"SELECT x.name, q.v FROM {s} x JOIN q ON q.pid = x.id", f"SELECT n, count(*) FROM {s} GROUP BY n", f"SELECT name, count(*) OVER () FROM {s}",
                     f"SELECT q.v, x.name FROM q, {s} x", f"SELECT v, (SELECT name FROM (SELECT * FROM p WHERE id > q.v LIMIT 4)) FROM q", f"SELECT name FROM (SELECT name FROM {s}) y", f"SELECT EXISTS (SELECT name FROM {s})", f"SELECT max(name) FROM {s}"])


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    a.add_argument("--seed", type=int, default=1)
    a.add_argument("--rounds", type=int, default=200)
    a.add_argument("--show", type=int, default=5)
    a.add_argument("--nested", action="store_true", help="also subqueries in subqueries (1 of 1,000 differs: which columns SQLite takes for read then)")
    a = a.parse_args()
    total = differ = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load, queries = tables(r), [query(r, a.nested) for _ in range(20)]
        db = sqlite3.connect(":memory:")
        for s in load:
            db.execute(s)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for q, line in zip(queries, out + ["{}"] * (len(queries) - len(out))):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error:
                want, failed = None, failed + 1
            if got.get("rows") != want:
                differ += 1
                if differ <= a.show:
                    print(f"seed {seed}: {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(got.get('rows', got))[:200]}\n  sqlite3 {str(want)[:200]}")
    print(f"{total} queries, {failed} fail in both, {differ} differ")
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
