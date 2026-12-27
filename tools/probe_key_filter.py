#!/usr/bin/env python3
"""Joins of a large table with small ones that have conditions of their own:
the large one is filtered by their keys first (src/keyfilter.c), and its keys
may be expressions (their values become a column: src/computed.c). Keys of all
types and affinities, NULLs, keys without a partner, inner and outer joins,
aggregates, groups, ORDER BY … LIMIT, subqueries, a few changes between.
Rows are compared as sets where no ORDER BY fixes them, REALs to 1e-9.

    python3 tools/probe_key_filter.py [--bin ./minidb] [--seed 1] [--rounds 12]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

TYPES = ["INT", "INTEGER", "REAL", "TEXT", "", "NUMERIC", "TEXT COLLATE NOCASE"]


def key(r, n, kind):
    v = r.randrange(n)
    k = r.random()
    if k < 0.06: return "NULL"
    if kind == "i": return str(v)
    if kind == "r": return "%d.%d" % (v, r.choice([0, 5]))
    if kind == "t": return "'%s%d'" % (r.choice(["k", "k", "k", "K"]), v)
    if kind == "n": return "'%d'" % v
    return r.choice([str(v), "'k%d'" % v, "'%d'" % v, "%d.0" % v])


def table(r, name, rows, n):
    cols = {"id": "INTEGER PRIMARY KEY"}
    kinds = {}
    for c in ("a", "b"):
        kinds[c] = r.choice("iiirttnm")
        cols[c] = r.choice({"i": ["INT", "INT", "REAL", "", "TEXT"], "r": ["REAL", "", "INT"], "t": ["TEXT", "TEXT", "", "TEXT COLLATE NOCASE"], "n": ["TEXT", "INT", ""], "m": TYPES}[kinds[c]])
    cols.update({"c": "TEXT", "x": "REAL", "y": "INT"})
    out = ["CREATE TABLE %s (%s)" % (name, ", ".join("%s %s" % z for z in cols.items()))]
    vals = ["(%d, %s, %s, 'c%d', %.3f, %s)" % (i, key(r, n, kinds["a"]), key(r, n, kinds["b"]), r.randrange(12), r.random() * 100, r.choice(["NULL", str(r.randrange(50))])) for i in range(1, rows + 1)]
    return out + ["INSERT INTO %s VALUES %s" % (name, ", ".join(vals[i:i + 2000])) for i in range(0, rows, 2000)]


def dim_cond(r, d):
    return r.choice(["{d}.c = 'c{n}'", "{d}.c IN ('c1', 'c{n}')", "{d}.y < {m}", "{d}.y BETWEEN {n} AND {m}", "{d}.x > 80", "{d}.y IS NULL", "{d}.c LIKE 'c1%'", "{d}.id < {m}", "{d}.id % 7 = {n}", "{d}.c = 'none'",
                     "{d}.id IN (SELECT y FROM e WHERE c = 'c{n}')", "({d}.y > 45 OR {d}.c = 'c{n}')"]).format(d=d, n=r.randrange(12), m=r.randrange(1, 50))


def on(r, d, s="s"):
    """an equality of s and the small table d"""
    k = r.choice(["a", "a", "b", "id", "y"])
    m = r.choice(["id", "id", "a", "a", "b", "y"])
    left = r.choice(["%s.%s" % (s, k)] * 6 + ["'k' || %s.%s" % (s, k), "%s.y + 1" % s, "%s.id %% 100" % s, "upper(%s.%s)" % (s, k), "+%s.%s" % (s, k), "substr(%s.%s, 1, 2)" % (s, k)])
    right = r.choice(["%s.%s" % (d, m)] * 7 + ["%s.id * 2" % d, "lower(%s.%s)" % (d, m)])
    e = "%s = %s" % ((left, right) if r.random() < 0.5 else (right, left))
    return e if r.random() < 0.8 else e + " AND " + r.choice(["{s}.x > {d}.x", "{s}.y <> {d}.y", "{s}.id > {d}.id", dim_cond(r, d)]).format(s=s, d=d)


def query(r):
    dims = r.sample(["d", "e"], r.choice([1, 1, 1, 2]))
    frm, where = "s", []
    for d in dims:
        j = r.choice(["JOIN", "JOIN", "JOIN", "LEFT JOIN"])
        frm += " %s %s ON %s" % (j, d, on(r, d, r.choice(["s", "s", "s", dims[0]]) if d != dims[0] else "s"))
        if r.random() < 0.85: where.append(dim_cond(r, d))
    if r.random() < 0.1: frm = "%s %s JOIN s ON %s" % (dims[0], r.choice(["", "LEFT", "FULL"]), on(r, dims[0])); where = [dim_cond(r, dims[0])] if r.random() < 0.8 else []; dims = dims[:1]
    if r.random() < 0.3: where.append(r.choice(["s.y < 25", "s.x > 50", "s.c <> 'c3'", "s.c = 'c5'", "s.id > 3000", "s.id % 3 = 1", "s.a IS NOT NULL"]))
    w = " WHERE " + " AND ".join(where) if where else ""
    d = dims[0]
    k = r.random()
    if k < 0.3: return "SELECT count(*), sum(s.x), min(s.id), max(%s.c), count(%s.id) FROM %s%s" % (d, d, frm, w), False
    if k < 0.45: return "SELECT %s.c, count(*), sum(s.x), sum(s.y) FROM %s%s GROUP BY %s.c" % (d, frm, w, d), False
    if k < 0.52: return "SELECT s.c, count(DISTINCT %s.id), avg(%s.x) FROM %s%s GROUP BY s.c" % (d, d, frm, w), False
    ids = ", ".join("%s.id" % t for t in ["s"] + dims)
    if k < 0.72: return "SELECT %s FROM %s%s ORDER BY s.%s, %s LIMIT %d" % (ids, frm, w, r.choice(["x", "x DESC", "y", "id DESC", "c", "a"]), ids, r.choice([3, 10, 50])), True
    if k < 0.8: return "SELECT %s, s.x, %s.c FROM %s%s" % (ids, d, frm, w), False
    if k < 0.83: return "SELECT %s.c, count(*), max(length(s.c || %s.c)), sum(s.x), s.c FROM %s%s GROUP BY %s.c, s.c" % (d, d, frm, w, d), False
    if k < 0.87: return "SELECT count(*), sum(i) FROM (SELECT s.id AS i FROM %s%s)" % (frm, w), False
    if k < 0.92: return "SELECT count(*) FROM s WHERE EXISTS (SELECT 1 FROM %s WHERE %s AND %s)" % (d, on(r, d), dim_cond(r, d)), False
    return "SELECT t.id, (SELECT count(*) FROM %s%s s.y = t.id) FROM d t WHERE t.id < 5" % (frm, w + " AND" if w else " WHERE"), False


def norm(rows):
    return [[round(v, 6) + 0.0 if isinstance(v, float) else v for v in x] for x in rows]


def same(a, b):
    if len(a) != len(b): return False
    for x, y in zip(a, b):
        for v, w in zip(x, y):
            if v != w and not (isinstance(v, (int, float)) and isinstance(w, (int, float)) and abs(v - w) <= 1e-9 * max(abs(v), abs(w))): return False
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0, help="of the large table (default 5000 to 9000)")
    ap.add_argument("--show", type=int, default=4)
    a = ap.parse_args()
    total = bad = slow = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        n = r.choice([60, 300, 1500])
        load = table(r, "s", a.rows or r.randrange(5000, 9000), n) + table(r, "d", r.choice([30, 200, 900]), n) + table(r, "e", r.choice([10, 80, 400]), n)
        if r.random() < 0.4: load.append("CREATE INDEX ix ON %s" % r.choice(["s (a)", "s (b, y)", "s (c)", "d (a)", "d (c)", "d (b)", "s (x)"]))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: db.execute(s)
        stmts, want = [], []
        for _ in range(a.queries):
            if r.random() < 0.04:
                s = r.choice(["UPDATE s SET a = b WHERE id % 50 = 1", "DELETE FROM d WHERE id % 9 = 2", "INSERT INTO e SELECT id + 5000, a, b, c, x, y FROM s LIMIT 20", "UPDATE d SET c = 'c1' WHERE y = 7"])
                try: db.execute(s)
                except sqlite3.Error: continue
                stmts.append((s, None)); want.append(None)
                continue
            q, full = query(r)
            steps = [0]
            def late():
                steps[0] += 1
                return steps[0] > 400
            db.set_progress_handler(late, 10000)
            try: rows = [list(x) for x in db.execute(q)]
            except sqlite3.Error:
                slow += 1
                continue
            finally: db.set_progress_handler(None, 0)
            stmts.append((q, full)); want.append(rows)
        p = subprocess.run([a.bin, "--json"], input=(";\n".join(load + [s for s, _ in stmts]) + ";\n").encode(), capture_output=True)
        out = p.stdout.decode().splitlines()[len(load):]
        if len(out) != len(stmts) or p.returncode:
            print("round %d: %d answers to %d statements, exit %d: %s" % (i, len(out), len(stmts), p.returncode, p.stderr.decode()[-800:]))
            bad += 1
        for (q, full), line, w in zip(stmts, out, want):
            if w is None: continue
            total += 1
            d = json.loads(line)
            g = d.get("rows")
            if g is not None and same(g if full else sorted(g, key=lambda x: repr(norm([x]))), w if full else sorted(w, key=lambda x: repr(norm([x])))): continue
            bad += 1
            if bad <= a.show: print("WRONG round %d: %s\n   sqlite3 %s\n   minidb  %s" % (i, q, str(w)[:250], str(g if g is not None else d)[:250]))
    print("%d queries (%d too slow for sqlite3), %d wrong" % (total, slow, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
