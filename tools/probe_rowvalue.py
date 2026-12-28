#!/usr/bin/env python3
"""Row values against sqlite3: (a, b) compared with =, <>, <, <=, >, >=,
IS [NOT] (rows of columns, literals, CASTs, COLLATE, row subqueries),
IN (SELECT …) / IN (VALUES …) / IN ((…), (…)), BETWEEN, CASE (a, b) WHEN,
keyset pages (WHERE (a, b) > (x, y) ORDER BY a, b LIMIT n; odd seeds
with indexes, so implied first-column ranges are used), joins ON (a, b) =
(x, y), and
UPDATE … SET (a, b) = (…) / (SELECT …) with a check of the table after.
Mixed affinities, NULLs and a NOCASE column; errors compared by message.

  tools/probe_rowvalue.py [--bin B] [--seed S] [--rounds N]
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
        if k < 0.12: return 'NULL'
        if k < 0.25: return f"'{r.choice(['a','A','b','1','2.0',' 3','x','2'])}'"
        if k < 0.35: return f"{r.randint(0,4)}.0"
        if k < 0.4: return f"{r.randint(0,4)}.5"
        return str(r.randint(0, 4))
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b INTEGER, c TEXT, d TEXT COLLATE NOCASE, e REAL)",
             "CREATE TABLE s (x, y INTEGER, z TEXT, w TEXT COLLATE NOCASE)"]
    setup.append("INSERT INTO t VALUES " + ", ".join(f"({i}, {val()}, {val()}, {val()}, {val()}, {val()})" for i in range(1, 40)))
    if seed % 2:  # odd seeds: indexes, so implied first-column ranges and pair equalities can use them
        setup += ["CREATE INDEX t_ab ON t(a, b)", "CREATE INDEX t_c ON t(c)", "CREATE INDEX t_de ON t(d, e)", "CREATE INDEX s_xy ON s(x, y)"]
    ns = r.randint(0, 15)
    if ns: setup.append("INSERT INTO s VALUES " + ", ".join(f"({val()}, {val()}, {val()}, {val()})" for i in range(ns)))
    tcols = ['a', 'b', 'c', 'd', 'e', 'id']
    scols = ['x', 'y', 'z', 'w']
    def elem():
        k = r.random()
        if k < 0.45: return 't.' + r.choice(tcols)
        if k < 0.75: return val()
        if k < 0.85: return f"CAST({r.choice(tcols)} AS {r.choice(['TEXT', 'INTEGER', 'REAL'])})"
        if k < 0.93: return f"{r.choice(tcols)} COLLATE {r.choice(['NOCASE', 'BINARY', 'RTRIM'])}"
        return f"+{r.choice(tcols)}"
    def row(n):
        return "(" + ", ".join(elem() for _ in range(n)) + ")"
    def side(n):
        k = r.random()
        if k < 0.75: return row(n)
        cols = ", ".join(r.choice(scols) for _ in range(n))
        return r.choice([f"(SELECT {cols} FROM s ORDER BY rowid LIMIT 1)",
                         f"(SELECT {cols} FROM s WHERE s.y = t.b ORDER BY rowid)",
                         f"(SELECT {', '.join(val() for _ in range(n))})"])
    def cond():
        n = r.choice([2, 2, 3])
        k = r.random()
        if k < 0.45:
            op = r.choice(['=', '<>', '<', '<=', '>', '>=', 'IS', 'IS NOT', '==', '!='])
            return f"{side(n)} {op} {side(n)}"
        neg = r.choice(['', 'NOT '])
        if k < 0.7:
            cols = ", ".join(r.choice(scols) for _ in range(n))
            src = r.choice([f"(SELECT {cols} FROM s)", f"(SELECT {cols} FROM s WHERE s.x IS NOT NULL)",
                            "(VALUES " + ", ".join("(" + ", ".join(val() for _ in range(n)) + ")" for _ in range(r.randint(1, 3))) + ")",
                            f"(SELECT {cols} FROM s WHERE s.y > t.id % 3)"])
            return f"{row(n)} {neg}IN {src}"
        if k < 0.8:
            return f"{row(n)} {neg}IN (" + ", ".join(row(n) for _ in range(r.randint(1, 3))) + ")"
        if k < 0.9:
            return f"{row(n)} {neg}BETWEEN {side(n)} AND {side(n)}"
        return f"CASE {row(n)} WHEN {side(n)} THEN 1 WHEN {row(n)} THEN 2 ELSE 0 END"
    qs = []
    for _ in range(50):
        k = r.random()
        if k < 0.5:
            qs.append(f"SELECT id, {cond()} FROM t ORDER BY id")
        elif k < 0.75:
            qs.append(f"SELECT id FROM t WHERE {cond()} ORDER BY id")
        elif k < 0.8:
            p, q = r.sample(['a', 'b', 'c', 'd', 'e'], 2)
            op = r.choice(['>', '>=', '<', '<='])
            qs.append(f"SELECT {p}, {q}, id FROM t WHERE ({p}, {q}) {op} ({val()}, {val()}) ORDER BY {p}, {q}, id LIMIT {r.randint(1, 8)}")
            qs.append(f"SELECT id FROM t WHERE ({val()}, {val()}) {op} ({p}, {q}) AND id > {r.randint(0, 20)} ORDER BY id")
            qs.append(f"SELECT t.id, s.rowid FROM t JOIN s ON (t.{p}, t.{q}) = (s.x, s.y) ORDER BY 1, 2")
        elif k < 0.85:
            p, q = r.sample(['a', 'b', 'c', 'd', 'e'], 2)
            qs.append(f"SELECT {p}, {q}, id FROM t WHERE ({p}, {q}, id) > ({val()}, {val()}, {r.randint(0, 40)}) ORDER BY {p}, {q}, id LIMIT {r.randint(1, 8)}")
        else:
            p, q = r.sample(['a', 'b', 'c', 'd', 'e'], 2)
            rhs = r.choice([row(2), f"(SELECT x, y FROM s WHERE s.y = t.id % 4 ORDER BY rowid)", f"({q}, {p})",
                            f"(SELECT {val()}, {val()})"])
            qs.append(f"UPDATE t SET ({p}, {q}) = {rhs} WHERE id % {r.randint(2, 5)} = {r.randint(0, 1)}")
            qs.append("SELECT * FROM t ORDER BY id")
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:')
    for st in setup: db.execute(st)
    for q, o in zip(qs, out[len(setup):]):
        total += 1
        try: ref = ('ok', [list(x) for x in db.execute(q).fetchall()])
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        got = ('ok', d.get('rows', [])) if d['ok'] else ('err', d['error']['message'])
        if got != ref:
            bad += 1
            if bad <= 5: print('BAD', seed, q, str(got)[:160], str(ref)[:160])
print(total, 'queries', bad, 'bad')
sys.exit(1 if bad else 0)
