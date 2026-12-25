#!/usr/bin/env python3
"""Joins with GROUP BY, whose rows are grouped before they are joined
(joingroups.c), against sqlite3.

A table of many rows (f) and smaller ones it refers to (d by a rowid, by a
unique text, e by d; m with several rows per key), with NULLs and keys
that find nothing. Random queries: INNER and LEFT JOINs in any order, f on
either side; conditions on f alone, on others, on both, in ON and WHERE;
GROUP BY f's key, a joined table's id, name or city; count, sum, avg,
total, min, max (FILTER, expressions), HAVING, ORDER BY … LIMIT.

  tools/probe_join_groups.py [--bin ./minidb] [--rounds N] [--queries N] [--rows N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r, n):
    k = r.choice([20, 200, 1500])
    gen = lambda m: f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {m}) "
    s = ["CREATE TABLE f (id INTEGER PRIMARY KEY, k INTEGER, j TEXT, a INTEGER, b REAL, c TEXT, st TEXT, big INTEGER, nc TEXT COLLATE NOCASE, any)",
         "CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, code TEXT UNIQUE, city INTEGER, e INTEGER, w REAL)",
         "CREATE TABLE e (id INTEGER PRIMARY KEY, label TEXT, z INTEGER)", "CREATE TABLE m (dk INTEGER, q INTEGER, t TEXT)",
         gen(n) + f"INSERT INTO f SELECT x, CASE WHEN x % 29 = 0 THEN NULL ELSE abs(random() % {k}) + 1 END, 'c' || (abs(random()) % {k}), x * 31 % 101 - 20, "
                  "CASE WHEN x % 13 = 0 THEN NULL ELSE (x * 37 % 1000) / 8.0 END, 't' || (x * 7 % 53), CASE x % 4 WHEN 0 THEN 'open' WHEN 1 THEN 'done' ELSE 'x' || (x % 5) END, "
                  "CASE WHEN x % 1000 = 1 THEN 4611686018427387904 ELSE x END, CASE x % 3 WHEN 0 THEN 'Ab' WHEN 1 THEN 'aB' ELSE 'c' END, CASE x % 5 WHEN 0 THEN 1 WHEN 1 THEN 1.0 WHEN 2 THEN '1' ELSE x % 7 END FROM s",
         gen(k) + "INSERT INTO d SELECT x, 'n' || (x % 17), CASE WHEN x % 11 = 0 THEN NULL ELSE 'c' || x END, x % 7, x % 9, x / 4.0 FROM s WHERE x % 10 <> 3",
         gen(8) + "INSERT INTO e SELECT x, 'l' || (x % 3), x % 2 FROM s",
         gen(k) + "INSERT INTO m SELECT x / 2, x, 'm' || (x % 6) FROM s"]
    s += [i for i in ["CREATE INDEX fk ON f (k)", "CREATE INDEX fks ON f (k, st)", "CREATE INDEX fj ON f (j)", "CREATE INDEX fst ON f (st)", "CREATE INDEX dc ON d (city)",
                      "CREATE INDEX fp ON f (k) WHERE st = 'open'", "CREATE INDEX mdk ON m (dk)", "CREATE INDEX fa ON f (a)"] if r.random() < 0.4]
    return s


def query(r):
    on = {"d": ["d.id = f.k", "f.k = d.id", "d.id = f.k", "d.code = f.j", "d.id = f.k AND d.city > 2", "d.id = f.k AND f.st = 'open'", "d.id = f.k AND f.a > d.city", "d.id = f.any"],
          "e": ["e.id = d.e", "e.id = d.e AND e.z = 1", "e.id = d.city"], "m": ["m.dk = f.k", "m.dk = d.id", "m.dk = f.k AND m.q > 5"]}
    tables = ["d"] + [t for t in ("e", "m") if r.random() < 0.3]
    left = lambda: r.choice(["JOIN", "JOIN", "LEFT JOIN"])
    if r.random() < 0.65:
        frm = "f " + " ".join(f"{left()} {t} ON {r.choice(on[t])}" for t in tables)
    else:
        frm = f"d {left()} f ON {r.choice(on['d'])}" + "".join(f" {left()} {t} ON {r.choice(on[t])}" for t in tables[1:])
    conds = ["f.st = 'open'", "f.a > 30", "f.b IS NOT NULL", "f.c LIKE 't1%'", "d.city IN (1, 2, 5)", "d.name <> 'n3'", "f.k > 10", "d.id IS NULL", "f.id IS NULL", "f.a + d.city > 3",
             "f.k = 7 OR d.city = 2", "f.nc = 'AB'", "d.w < 50", "f.id % 3 = 1", "coalesce(d.city, f.k) > 2", "f.k IN (SELECT q FROM m)", "f.big < 100000", "d.city = 3"]
    where = " AND ".join(r.sample(conds, r.choice([0, 0, 1, 1, 2])))
    keys = {"f.k": ["f.k", "f.k + 1"], "d.id": ["d.id", "d.name", "d.city"], "d.city": ["d.city"], "d.name": ["d.name", "upper(d.name)"], "f.k, d.name": ["f.k", "d.name"],
            "d.city, f.st": ["d.city", "f.st"], "f.j": ["f.j"], "d.city % 3": ["d.city % 3"], "f.st": ["f.st"], "d.code": ["d.code"], "f.nc": ["count(*)"], "f.k, d.city": ["f.k", "d.city"]}
    if "e" in tables:
        keys.update({"e.label": ["e.label"], "e.id": ["e.id", "e.label", "e.z"], "e.label, d.city": ["e.label", "d.city"]})
    if "m" in tables:
        keys.update({"m.t": ["m.t"], "m.q": ["m.q"]})
    by = r.choice(list(keys))
    arg = lambda: r.choice(["f.a", "f.id", "f.a * 2", "f.b", "f.c", "f.big", "f.a + f.k", "length(f.c)", "f.j", "f.nc", "f.any", "abs(f.a)"])
    num = lambda: r.choice(["f.a", "f.id", "f.a * 2", "f.a + f.k", "f.big", "length(f.c)", "f.a", "abs(f.a)"])

    def agg():
        k = r.random()
        flt = f" FILTER (WHERE {r.choice(conds[:4])})" if r.random() < 0.12 else ""
        if k < 0.3:
            return "count(*)" + flt
        if k < 0.5:
            return f"count({arg()}){flt}"
        if k < 0.75:
            return f"{r.choice(['sum', 'total', 'avg'])}({num()}){flt}"
        if k < 0.8:
            return f"round(sum(f.b), 6){flt if False else ''}"
        if k < 0.84:
            return r.choice(["count(DISTINCT f.a)", "sum(d.city)", "count(d.id)", "max(d.w)"])
        return f"{r.choice(['min', 'max'])}({r.choice(['f.a', 'f.b', 'f.c', 'f.id', 'f.j', 'f.big', 'f.a - f.k', 'upper(f.nc)'])}){flt}"

    cols = [r.choice(keys[by]) for _ in range(r.choice([1, 1, 2]))] + [agg() for _ in range(r.choice([1, 1, 2, 3]))]
    r.shuffle(cols)
    q = f"SELECT {', '.join(c + f' AS x{i}' for i, c in enumerate(cols))} FROM {frm}" + (f" WHERE {where}" if where else "") + f" GROUP BY {by}"
    if r.random() < 0.2:
        q += f" HAVING {r.choice(['count(*) > 3', 'max(f.a) > 70', 'sum(f.a) > 100', 'x0 IS NOT NULL'])}"
    ordered = r.random() < 0.4
    if ordered:
        q += " ORDER BY " + ", ".join(f"{i + 1}{r.choice(['', ' DESC'])}" for i in r.sample(range(len(cols)), len(cols))) + f" LIMIT {r.choice([1, 5, 50, 10000])}"
    return q, ordered


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=15)
    ap.add_argument("--queries", type=int, default=80)
    ap.add_argument("--rows", type=int, default=0, help="rows of f (0: 5000 to 20000)")
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        own = random.Random(-seed)
        lite.create_function("random", 0, lambda own=own: own.getrandbits(64) - 2**63)  # (the same rows each time)
        tables = setup(r, a.rows or r.randint(5000, 20000))
        for s in tables:
            lite.execute(s)
        # (random() above: the rows themselves go to minidb)
        load = [s for s in tables if s.startswith("CREATE TABLE")]
        for t in ("f", "d", "e", "m"):
            rows = lite.execute(f"SELECT * FROM {t}").fetchall()
            for i in range(0, len(rows), 1000):
                vals = ", ".join("(" + ", ".join("NULL" if v is None else repr(v) for v in row) + ")" for row in rows[i:i + 1000])
                load.append(f"INSERT INTO {t} VALUES {vals}")
        load += [s for s in tables if s.startswith("CREATE INDEX")]
        qs = [query(r) for _ in range(a.queries)]
        p = subprocess.run([a.bin, "--json"], input=";\n".join(load + [q for q, _ in qs]) + ";\n", capture_output=True, text=True)
        out = p.stdout.splitlines()
        if p.returncode or len(out) != len(load) + len(qs):
            n = len(out) - len(load)
            print(f"seed {seed}: exit code {p.returncode} at {qs[n][0] if 0 <= n < len(qs) else '?'}\n{p.stderr[-3000:]}")
            return 1
        for (q, ordered), line in zip(qs, out[len(load):]):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in lite.execute(q).fetchall()]
            except sqlite3.Error as e:
                failed += 1
                if got["ok"] and not ("overflow" in str(e) and " LIMIT " in q):  # (in a group that is not among the first)
                    bad += 1
                    print(f"seed {seed}: {q}\n  minidb {line[:300]}\n  sqlite {e}")
                continue
            rows = got.get("rows")
            key = lambda x: json.dumps(x)
            if not got["ok"] or (rows != want and sorted(rows, key=key) != sorted(want, key=key)) or (ordered and rows != want):
                bad += 1
                print(f"seed {seed}: {q}\n  minidb {line[:400]}\n  sqlite {json.dumps(want)[:400]}")
        if bad > 5:
            break
    print(f"{total} queries, {failed} fail in both, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
