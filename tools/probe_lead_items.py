#!/usr/bin/env python3
"""Joins with ORDER BY x [, id] LIMIT k, DISTINCT x and GROUP BY x, where an
index of one table, on columns or on expressions, has the order: the first
rows of that table lead (lead.c), and of rows with equal x only as many as the
order by their rowids tells (Scan.order_ties); also beside x [NOT] IN (SELECT …)
with the same values for all rows (cold_index.c lists_read). Each query in a process of its
own on a file, changes between them; against sqlite3. Best with a build whose
LARGE_TABLE_ROWS is small (tools/cold_probes.sh), else with --rows 9000.

  tools/probe_lead_items.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N] [--rows N] [--show N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ORDERS = ["lower(o.s)", "o.k * 2", "o.k", "o.n", "o.at", "substr(o.at, 1, 7)", "o.s", "u.name", "lower(u.name)", "u.city", "abs(o.n - 500)"]
INDEXES = ["o(lower(s))", "o(k * 2)", "o(k)", "o(n)", "o(at)", "o(substr(at, 1, 7))", "o(s)", "o(uid)", "o(uid, at)", "u(name)", "u(lower(name))", "u(city)", "u(city, name)", "o(n DESC)", "o(s, at)", "o(at) WHERE k > 3",
           "o(abs(n - 500), k)"]
LISTS = ["o.uid NOT IN (SELECT id FROM u WHERE city = 'Oslo')", "o.uid IN (SELECT id FROM u WHERE city <> 'Oslo')", "o.s NOT IN (SELECT s FROM o WHERE k = 100)", "o.k IN (SELECT k FROM o WHERE id < 4) AND o.n > 100",
         "(o.k = 2 OR o.uid IN (SELECT id FROM u WHERE name LIKE 'A%'))", "o.k NOT IN (SELECT substr(at, 7, 1) FROM o WHERE id < 5)", "o.uid NOT IN (SELECT uid FROM o WHERE id < 9)", "o.s IN (SELECT 'open' COLLATE NOCASE)",
         "o.uid IN (SELECT id FROM u WHERE id < 0)", "o.k + 1 NOT IN (SELECT k FROM o WHERE id % 40 = 7)", "NOT (o.uid IN (SELECT id FROM u WHERE id % 3 = 1))", "o.n IN (SELECT n * 1.0 FROM o WHERE id % 3 = 1)"]
CHANGES = ["UPDATE o SET s = 'aaa' WHERE id = 5", "DELETE FROM o WHERE id % 50 = 3", "INSERT INTO o(uid, s, k, n, at) VALUES (1, 'zz', 9, -4, '2025-01-01')", "UPDATE u SET name = 'Zed' WHERE id = 2",
           "UPDATE o SET n = NULL WHERE id % 40 = 1", "UPDATE o SET k = 0, s = 'done', n = NULL, at = '2024-01-01' WHERE id > 20 AND id % 31 = 7", "UPDATE o SET k = 7, s = 'open', n = 999, at = '2024-12-28' WHERE id % 29 = 7"]


def tables(r, n):
    m = max(5, n // r.choice([2, 10, 40]))
    user = lambda i: f"({i}, '{r.choice(['Ann', 'bob', 'Cid'])}{r.randrange(m)}', '{r.choice(['Rome', 'Oslo', 'Paris'])}')"
    order = lambda: (f"({r.choice(['NULL'] + [r.randrange(1, m + 3)] * 9)}, '{r.choice(['Open', 'open', 'done', 'NEW'])}', {r.randrange(8)}, {r.choice(['NULL', r.randrange(1000)])}, "
                     f"'2024-{r.randrange(1, 13):02d}-{r.randrange(1, 29):02d}')")
    sql = ["CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, city TEXT)", "CREATE TABLE o(id INTEGER PRIMARY KEY, uid INT, s TEXT, k INT, n INT, at TEXT)", "INSERT INTO u VALUES " + ", ".join(user(i) for i in range(1, m + 1))]
    sql += ["INSERT INTO o(uid, s, k, n, at) VALUES " + ", ".join(order() for _ in range(min(500, n - i))) for i in range(0, n, 500)]
    return sql + [f"CREATE INDEX i{i} ON {x}" for i, x in enumerate(r.sample(INDEXES, r.choice([2, 3, 5])))]


def query(r):
    x, d, k = r.choice(ORDERS), r.choice(["", " DESC"]), r.random()
    own = x[x.index(".") - 1]
    frm = r.choice(["o JOIN u ON u.id = o.uid", "o LEFT JOIN u ON u.id = o.uid", "u JOIN o ON o.uid = u.id", "u LEFT JOIN o ON o.uid = u.id"])
    where = r.choice([""] * 3 + [" WHERE o.k > 3", " WHERE u.city = 'Oslo'", " WHERE o.s LIKE 'o%'", " WHERE o.n > 900", " WHERE u.id > 5 AND o.k <> 2", " WHERE o.k > 100"])
    if r.random() < 0.3:
        where = " WHERE " + r.choice(LISTS) + r.choice(["", "", " AND o.k <> 2", " AND o.at > '2024-02'"])
    limit = f" LIMIT {r.choice([1, 3, 10, 30])}" + r.choice(["", " OFFSET 7"])
    if own == "o" and "u." not in where and r.random() < 0.3:
        return f"SELECT o.id, {x} FROM o{where} ORDER BY {x}{d}, o.id{r.choice([d, d, ''])}{limit}"
    if k < 0.6:
        return f"SELECT o.id, u.id, u.name, {x} FROM {frm}{where} ORDER BY {x}{d}, {own}.id{r.choice([d, d, d, ' DESC', ''])}, o.id, u.id{limit}"
    if k < 0.75:
        return f"SELECT DISTINCT {x} FROM {frm}{where} ORDER BY {x}{d}{limit}"
    if k < 0.9:
        return f"SELECT {x}, count(*), sum(o.n) FROM {frm}{where} GROUP BY {x} ORDER BY {x}{d}{limit}"
    return f"SELECT {x} FROM {frm}{where} ORDER BY {x}{d}{limit}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=20)
    p.add_argument("--queries", type=int, default=12)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--rows", type=int, default=0)
    p.add_argument("--show", type=int, default=5)
    a = p.parse_args()
    if a.bin.endswith("cold_shell.py"):  # (this is one already)
        a.bin = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = tables(r, a.rows or r.choice([60, 400, 3000]))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load:
            db.execute(s)
        with tempfile.TemporaryDirectory() as folder:
            run = lambda *s: subprocess.run([a.bin, "--json", os.path.join(folder, "t.db")], input=";\n".join(s) + ";\n", capture_output=True, text=True).stdout.splitlines()
            run(*load)
            for _ in range(a.queries):
                if r.random() < 0.15:
                    s = r.choice(CHANGES)
                    db.execute(s)
                    run(s)
                q = query(r)
                want, out = [list(x) for x in db.execute(q)], run(q)
                got = json.loads(out[0]).get("rows", out) if out else None
                total += 1
                if got != want:
                    differ += 1
                    if differ <= a.show:
                        print(f"seed {seed}: {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(got)[:200]}\n  sqlite3 {str(want)[:200]}")
    print(f"{total} queries, {differ} differ")


if __name__ == "__main__":
    main()
