#!/usr/bin/env python3
"""Views, WITH tables and FROM subqueries whose columns or WHERE hold
subqueries (fold_sub.c), against sqlite3: counts and lookups per row,
EXISTS, IN (SELECT …), subqueries in them, names with and without a table,
the same names inside and outside, FROM subqueries that read columns of the
query around theirs; read alone, joined, one from another,
in WHERE, ORDER BY, GROUP BY, aggregates, windows, UPDATE and DELETE.

  tools/probe_fold_subs.py [--bin ./minidb] [--rounds N] [--queries N] [--rows N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCHEMA = ["CREATE TABLE a (id INTEGER PRIMARY KEY, k INT, name TEXT, x)",
          "CREATE TABLE b (id INTEGER PRIMARY KEY, aid INT, k INT, name TEXT, v INT)",
          "CREATE TABLE c (code TEXT PRIMARY KEY, bid INT, v REAL)"]
INDEXES = ["CREATE INDEX b_aid ON b (aid)", "CREATE INDEX b_k ON b (k, v)", "CREATE INDEX c_b ON c (bid)", "CREATE INDEX a_k ON a (k)"]


# FROM subqueries that read the row around the query that they are in
OUTER = ["(SELECT max(v) FROM (SELECT v FROM b WHERE aid = p.id))", "(SELECT max(t.z) FROM (SELECT v + p.k AS z, k FROM b) t WHERE t.k = 3)",
         "(SELECT z FROM (SELECT v AS z, b.id AS bid FROM b WHERE b.aid = p.id) ORDER BY z DESC, bid LIMIT 1)", "(SELECT count(*) FROM (SELECT b.k AS k, name FROM b WHERE b.v > p.k) t WHERE t.k = p.k)",
         "(SELECT sum(k) FROM (SELECT p.k AS k FROM b WHERE aid = p.id))", "(SELECT count(y) FROM (SELECT x AS y FROM b))", "(SELECT group_concat(q, ',') FROM (SELECT p.name || b.v AS q FROM b WHERE aid = p.id ORDER BY b.id))",
         "EXISTS (SELECT 1 FROM (SELECT aid AS z, v FROM b WHERE v > p.k) t WHERE t.z = p.id)", "p.k IN (SELECT z FROM (SELECT k + p.id AS z FROM b) WHERE z < 9)",
         "(SELECT count(*) FROM (SELECT aid, k FROM b WHERE v > p.k) t LEFT JOIN (SELECT bid, p.k AS pk FROM c) u ON u.bid = t.aid WHERE u.pk IS NULL)",
         "(SELECT min(t.name) FROM (SELECT * FROM b WHERE aid = p.id) t JOIN (SELECT p.k AS k, id FROM a WHERE a.k = p.k) s ON s.k = t.k)",
         "(SELECT max(n) FROM (SELECT (SELECT count(*) FROM c WHERE c.bid = b.id AND c.v > p.k) AS n FROM b WHERE b.aid = p.id))",
         "(SELECT m FROM (SELECT max(v) AS m FROM b WHERE aid = p.id))", "(SELECT count(*) FROM (SELECT DISTINCT k FROM b WHERE aid = p.id))",
         "(SELECT max(n) FROM (SELECT p.id AS n, p.k AS k, v FROM b) t WHERE t.k = p.k AND t.v > t.n)", "(SELECT sum(w) FROM (SELECT z + p.k AS w FROM (SELECT v + p.id AS z, aid FROM b) WHERE aid = p.k))",
         "(SELECT count(*) FROM (SELECT * FROM (SELECT * FROM b WHERE k = p.k) WHERE aid > p.id))", "(SELECT p.k + max(id) FROM (SELECT id, p.name AS name FROM b) t WHERE t.name = 'n3')"]


def value(r):
    """A result column or condition with a subquery; the folded query reads a as p."""
    return r.choice([
        "(SELECT count(*) FROM b WHERE b.aid = p.id)", "(SELECT count(*) FROM b WHERE aid = p.id AND v > p.k)", "(SELECT max(v) FROM b WHERE aid = p.id)",
        "(SELECT name FROM b WHERE b.id = p.k)", "(SELECT b.name || p.name FROM b WHERE b.id = p.k)", "(SELECT q.name FROM a AS q WHERE q.id = p.k)",
        "coalesce((SELECT sum(v) FROM b WHERE aid = p.id), 0)", "(SELECT count(*) FROM b)", "(SELECT v FROM b WHERE aid = p.id ORDER BY v DESC, b.id LIMIT 1)",
        "EXISTS (SELECT 1 FROM b WHERE aid = p.id AND k = p.k)", "p.k IN (SELECT k FROM b WHERE v > 5)", "p.id IN (SELECT aid FROM b WHERE b.k = p.k)",
        "(SELECT count(*) FROM b JOIN c ON c.bid = b.id WHERE aid = p.id)", "(SELECT count(*) FROM b WHERE aid = p.id AND EXISTS (SELECT 1 FROM c WHERE bid = b.id AND c.v > p.k))",
        "(SELECT count(*) FROM b WHERE b.name = x)", "(SELECT min(name) FROM b WHERE k = p.k)", "(SELECT max(b.v) - p.k FROM b WHERE b.aid = p.id GROUP BY b.k ORDER BY b.k LIMIT 1)",
        "CASE WHEN p.k > 3 THEN (SELECT count(*) FROM c WHERE bid = p.id) ELSE -1 END", "(SELECT group_concat(v) FROM (SELECT v FROM b WHERE aid = p.id ORDER BY v))", "(SELECT count(DISTINCT k) FROM b WHERE aid IN (p.id, p.k))",
        "(SELECT v FROM c WHERE code = 'c' || p.id)", "(SELECT json_group_array(v) FROM b WHERE aid = p.id AND v IS NOT NULL)", "(SELECT n FROM (SELECT count(*) AS n FROM b))", "(SELECT p.k + 1)"] + OUTER)


def source(r, name, depth=0):
    """The text of a query with columns id, k, n, m (and name)."""
    where = r.choice(["", "", "", " WHERE p.k > 2", f" WHERE {value(r)} > 1", " WHERE EXISTS (SELECT 1 FROM b WHERE aid = p.id)", " WHERE p.id IN (SELECT aid FROM b)", " WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.aid = p.id AND b.v > 10)"])
    frm = "a p" if depth or r.random() < 0.8 else r.choice(["a p JOIN b o ON o.id = p.k", "(SELECT * FROM a WHERE k < 8) p", "(SELECT id, k, name, x, (SELECT count(*) FROM b WHERE aid = a.id) AS nn FROM a) p"])
    return f"SELECT p.id, p.k, {value(r)} AS n, {r.choice([value(r), 'p.x'])} AS m, p.name FROM {frm}{where}{r.choice(['', '', '', ' ORDER BY p.id DESC', ' ORDER BY n, p.id'])}"


def query(r, views):
    v = r.choice(views)
    pre = ""
    k = r.random()
    if k < 0.2:
        pre, v = f"WITH w AS ({source(r, 'w')}) ", "w"
    elif k < 0.4:
        v = f"({source(r, 's')})"
    elif k < 0.45:
        pre, v = "WITH b AS (SELECT 1 AS id, 2 AS aid, 3 AS k, 'z' AS name, 4 AS v) ", v
    t = f"{v} s" if r.random() < 0.8 or v[0] == "(" else v
    q = "s." if t.endswith(" s") and r.random() < 0.6 else ""
    c = lambda s="id k n m name n m": q + r.choice(s.split())
    w = r.choice(["", "", f" WHERE {q}n > 1", f" WHERE {q}id = {r.randint(1, 20)}", f" WHERE {q}k < 5 AND {q}m IS NOT NULL", f" WHERE {q}n = {q}m", f" WHERE {q}n > (SELECT avg(n) FROM {views[0]})",
                  f" WHERE {q}id IN (SELECT aid FROM b WHERE v > {q}n)", f" WHERE {q}n BETWEEN 1 AND 4 OR {q}k = 3", f" WHERE EXISTS (SELECT 1 FROM b WHERE b.aid = {q or t.split()[-1] + '.'}id AND b.v < {q or t.split()[-1] + '.'}n)"])
    k = r.random()
    if k < 0.3:
        return pre + f"SELECT {r.choice(['*', c() + ', ' + c(), q + 'id, ' + c('n m'), 'count(*)'])} FROM {t}{w}"
    if k < 0.55:
        return pre + f"SELECT {q}id, {c('n m')} FROM {t}{w} ORDER BY {c('n m id k')}{r.choice(['', ' DESC'])}, {q}id{r.choice(['', ' LIMIT 5', ' LIMIT 3 OFFSET 2'])}"
    if k < 0.7:
        g = c("n m k")
        return pre + f"SELECT {g}, count(*), {r.choice(['max', 'min', 'sum', 'count'])}({c('n k id')}) FROM {t}{w} GROUP BY {g} ORDER BY 1, 2"
    if k < 0.78:
        return pre + f"SELECT DISTINCT {c('n m')} FROM {t}{w} ORDER BY 1"
    if k < 0.84:
        return pre + f"SELECT {q}id, sum({c('n k')}) OVER (ORDER BY {q}id) FROM {t}{w} ORDER BY {q}id"
    s = "s"
    t = f"{v} s"
    on = r.choice(["b.aid = s.id", "b.aid = s.id", "b.k = s.k", "b.v = s.n", "b.id = s.id AND b.v > s.m"])
    w = r.choice(["", " WHERE s.n > 1", " WHERE b.v > 3", " WHERE s.id < 9 AND b.k > 1"])
    return pre + f"SELECT s.id, s.{r.choice('nmk')}, b.id FROM {r.choice([f'{t} JOIN b ON {on}', f'b JOIN {t} ON {on}', f'b LEFT JOIN {t} ON {on}', f'{t} LEFT JOIN b ON {on}'])}{w} ORDER BY 3, 1, 2"


def change(r, views):
    v = r.choice(views)
    return r.choice([f"UPDATE a SET x = (SELECT n FROM {v} s WHERE s.id = a.id) WHERE k < 4", f"DELETE FROM a WHERE id IN (SELECT id FROM {v} WHERE n = 0) AND k = 1",
                     f"INSERT INTO c SELECT 'i' || id || '{r.randint(0, 10 ** 9)}', id, n FROM {v} WHERE id < 4"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=30)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        n = a.rows
        row = lambda *v: "(" + ", ".join("NULL" if x is None else repr(x) for x in v) + ")"
        load = SCHEMA + ["INSERT INTO a VALUES " + ", ".join(row(i, r.randint(0, 9), r.choice(["n%d" % r.randint(0, 9), None]), r.choice([None, r.randint(0, 9), "n%d" % r.randint(0, 9), 2.5])) for i in range(1, n + 1)),
                         "INSERT INTO b VALUES " + ", ".join(row(i, r.choice([None] + [r.randint(1, n)] * 9), r.randint(0, 9), "n%d" % r.randint(0, 9), r.choice([None] + [r.randint(0, 15)] * 9)) for i in range(1, 3 * n)),
                         "INSERT INTO c VALUES " + ", ".join(row("c%d" % i, r.randint(1, 3 * n), r.randint(0, 40) / 4) for i in range(1, 2 * n))]
        load += [i for i in INDEXES if r.random() < 0.5]
        views = [f"v{i}" for i in range(3)]
        load += [f"CREATE VIEW {v} AS {source(r, v)}" for v in views]
        load += [f"CREATE VIEW v3 AS SELECT id, k, n + 1 AS n, m, name FROM v0{r.choice(['', ' WHERE n > 0', ' s WHERE s.k > 1'])}", f"CREATE VIEW v4 (id, k, n, m, name) AS {source(r, 'v4', 1)}"]
        views += ["v3", "v4"]
        for s in load:
            lite.execute(s)
        qs = [query(r, views) if r.random() < 0.95 else change(r, views) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print(f"seed {seed}: {len(out)} answers to {len(load) + len(qs)} statements")
            sys.exit(1)
        for q, line in zip(qs, out[len(load):]):
            g = json.loads(line)
            try:
                w = [list(x) for x in lite.execute(q).fetchall()]
            except sqlite3.Error as e:
                w = str(e)
            total += 1
            if isinstance(w, str) and not g["ok"]:
                failed += 1
            elif isinstance(w, str) or not g["ok"] or json.dumps(g.get("rows", [])) != json.dumps(w):
                bad += 1
                if bad <= 5:
                    print(f"seed {seed}: {q}\n  minidb {json.dumps(g.get('rows', g.get('error')))[:400]}\n  sqlite {json.dumps(w)[:400]}")
                    for v in load[-5:]:
                        if v.split()[2] in q.replace("(", " ").split():
                            print("   ", v)
    print(f"{total} queries, {failed} fail in both, {bad} differ")
    sys.exit(bad > 0)


main()
