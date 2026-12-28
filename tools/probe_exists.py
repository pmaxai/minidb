#!/usr/bin/env python3
"""EXISTS / NOT EXISTS correlated through one equality (select.c
exists_by_set: from the second outer row on, the inner values of the rows
that pass the rest of WHERE are a hash set) against sqlite3: mixed
affinities and NULLs on both sides, a NOCASE column, extra inner terms,
outer terms, LIMIT, an aggregate subquery (always a row), a second
correlated term (not by the set), outputs in order.

  tools/probe_exists.py [--bin B] [--seed S] [--rounds N]
"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options(20)
binp = OPT.bin
bad = 0; total = 0
for seed in range(OPT.seed, OPT.seed + OPT.rounds):
    r = random.Random(seed)
    def val():
        k = r.random()
        if k < 0.1: return 'NULL'
        if k < 0.2: return f"'{r.choice(['a','A','b','1','2.0',' 3','x'])}'"
        if k < 0.3: return f"{r.randint(0,6)}.0"
        if k < 0.35: return f"{r.randint(0,6)}.5"
        return str(r.randint(0, 6))
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b INTEGER, c TEXT, d TEXT COLLATE NOCASE)",
             "CREATE TABLE s (k, m INTEGER, n TEXT, p TEXT COLLATE NOCASE)", "CREATE TABLE u (x INTEGER, y TEXT COLLATE NOCASE)"]
    setup.append("INSERT INTO t VALUES " + ", ".join(f"({i}, {val()}, {val()}, {val()}, {val()})" for i in range(1, 60)))
    ns = r.randint(0, 25)
    if ns: setup.append("INSERT INTO s VALUES " + ", ".join(f"({val()}, {val()}, {val()}, {val()})" for i in range(ns)))
    nu = r.randint(0, 20)
    if nu: setup.append("INSERT INTO u VALUES " + ", ".join(f"({val()}, {val()})" for i in range(nu)))
    qs = []
    for _ in range(60):
        oc = r.choice(['a', 'b', 'c', 'd', 'id'])
        ic = r.choice(['k', 'm', 'n', 'p'])
        eq = r.choice([f"s.{ic} = t.{oc}", f"t.{oc} = s.{ic}"])
        rest = r.choice(["", f" AND s.m > {r.randint(0,5)}", f" AND s.n IS NOT NULL", f" AND (s.k < 3 OR s.p = 'a')", f" AND s.m IN (1, 2, 3)"])
        rest2 = r.choice(["", " AND t.b > 1", " OR t.a IS NULL"])
        neg = r.choice(["", "NOT "])
        kind = r.choice(["JOIN", "JOIN", "LEFT JOIN", "FULL JOIN"])
        join = f"s {kind} u ON {r.choice(['u.x = s.k', 'u.y = s.n', 's.p = u.y', 'u.x = s.m AND u.y <> 1', 'u.x > s.m', 'u.x = s.k AND s.m = t.b'])}"
        far = r.choice([f"u.x = t.{oc}", f"t.{oc} = u.y"])
        more = r.choice(["", rest, " AND u.y IS NOT NULL", " AND u.x < 4", " AND u.x IS NULL", " AND u.x + s.m > 3"])
        if r.random() < 0.4:
            qs.append(r.choice([
                f"SELECT id FROM t WHERE {neg}EXISTS (SELECT 1 FROM {join} WHERE {r.choice([eq, far])}{more}){rest2} ORDER BY id",
                f"SELECT id, {neg}EXISTS (SELECT * FROM {join} WHERE {r.choice([eq, far])}{more}) FROM t ORDER BY id",
                f"SELECT count(*) FROM t WHERE {neg}EXISTS (SELECT 1 FROM s, u WHERE {far} AND u.x = s.k{more})",
                f"SELECT id FROM t WHERE EXISTS (SELECT 1 FROM {join} WHERE {eq} AND EXISTS (SELECT 1 FROM u z JOIN s w ON w.k = z.x WHERE z.x = u.x)) ORDER BY id",
            ]))
            continue
        qs.append(r.choice([
            f"SELECT id FROM t WHERE {neg}EXISTS (SELECT 1 FROM s WHERE {eq}{rest}){rest2} ORDER BY id",
            f"SELECT id, {neg}EXISTS (SELECT * FROM s WHERE {eq}{rest}) FROM t ORDER BY id",
            f"SELECT count(*) FROM t WHERE {neg}EXISTS (SELECT s.k FROM s WHERE {eq}{rest} LIMIT 1)",
            f"SELECT count(*) FROM t WHERE EXISTS (SELECT count(*) FROM s WHERE {eq}{rest})",
            f"SELECT id FROM t WHERE EXISTS (SELECT 1 FROM s AS x WHERE x.{ic} = t.{oc} AND x.m = t.b) ORDER BY id",
        ]))
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:')
    for st in setup: db.execute(st)
    for q, o in zip(qs, out[len(setup):]):
        total += 1
        ref = [list(x) for x in db.execute(q).fetchall()]
        got = json.loads(o).get('rows')
        if got != ref:
            bad += 1
            if bad <= 5: print('BAD', q, str(got)[:120], str(ref)[:120])
print(total, 'queries', bad, 'bad')
sys.exit(1 if bad else 0)
