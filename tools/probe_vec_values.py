#!/usr/bin/env python3
"""Distances as values: in sums and averages, groups, CASE and FILTER, scores
with other columns and functions, conditions, windows. Whole tables work them
out for a block of rows at a time (colexpr.c); the same statements run with
MINIDB_FILTER_SCAN=rows, which reads row by row. Some vectors are NULL, zero or
have other numbers of dimensions (an error either way).

usage: tools/probe_vec_values.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def number(r, depth=0):
    """an expression of numbers, with distances here and there"""
    k = r.random()
    if depth > 2 or k < 0.45:
        d = "vec_distance_%s(%s)" % (r.choice(["cosine", "cosine", "l2"]), ", ".join(r.sample(["v", "(SELECT v FROM qs WHERE id = %d)" % r.randint(1, 9)], 2)))
        return r.choice([d, d, d, "a", "b", str(r.choice([1, 2, 0.5, 0, -3]))])
    x, y = number(r, depth + 1), number(r, depth + 1)
    return r.choice(["(%s + %s)", "(%s - %s)", "%s * %s", "%s / %s", "min(%s, %s)", "max(%s, %s)", "coalesce(%s, %s)", "nullif(%s, %s)", "pow(%s, %s)", "CASE WHEN a > 3 THEN %s ELSE %s END", "iif(%s > 0.7, %s, b)",
                     "(%s < %s)", "round(%s, 2) + %s", "exp(-abs(%s)) + %s", "sqrt(abs(%s)) * %s", "sign(%s - %s)", "(%s BETWEEN 0.2 AND %s)", "abs(%s) %% %s"]) % (x, y)


def condition(r):
    return r.choice(["%s > %s" % (number(r, 1), number(r, 2)), "a < 5", "b > 0", "s LIKE '%%%d%%'" % r.randint(0, 9), number(r, 1), "NOT %s < 1" % number(r, 2), "(%s < 0.5 OR a = 2)" % number(r, 2), "id > %d" % r.choice([10, 3000]), "id IN (1, 5, 77, 990)"])


def query(r):
    e, f = number(r), number(r)
    w = " AND ".join(condition(r) for _ in range(r.choice([0, 0, 1, 1, 2])))
    w = " WHERE " + w if w else ""
    k = r.random()
    if k < 0.25: return "SELECT avg(%s), sum(%s), count(%s), total(%s) FROM t%s" % (e, f, e, e, w)
    if k < 0.35: return "SELECT max(%s), min(%s), count(*) FILTER (WHERE %s > 0.5) FROM t%s" % (e, f, e, w)
    if k < 0.55: return "SELECT %s, avg(%s), max(%s), count(*) FROM t%s GROUP BY 1 ORDER BY 1 LIMIT 20" % (r.choice(["a", "s", "a % 3"]), e, f, w)
    if k < 0.62: return "SELECT round(%s, 1) AS k, count(*), sum(b) FROM t%s GROUP BY k ORDER BY k LIMIT 20" % (e, w)
    if k < 0.85: return "SELECT id, %s FROM t%s ORDER BY %s%s, id LIMIT %d" % (f, w, e, r.choice(["", " DESC"]), r.choice([1, 5, 30]))
    if k < 0.9: return "SELECT count(*), sum(id) FROM t WHERE %s" % condition(r)
    if k < 0.95: return "SELECT q.id, (SELECT %s FROM t%s) FROM qs q ORDER BY q.id" % (r.choice(["avg(%s)" % e, "max(%s)" % e, "count(*)", "sum(b)"]), w)
    return "SELECT id FROM (SELECT id, row_number() OVER (PARTITION BY a ORDER BY %s, id) AS n FROM t%s) WHERE n <= 2 ORDER BY id" % (e, w)


def joined(r, q):
    """… the same with another table, whose columns are part of the scores"""
    how = r.choice(["JOIN", "JOIN", "LEFT JOIN"])
    q = q.replace(" FROM t", " FROM t %s d ON d.did = t.a" % how)
    for c, x in (("b)", "w)"), ("b,", "w,"), ("a %", "w %"), ("SELECT s,", "SELECT d.name,"), ("a < 5", "w < 5")):
        if r.random() < 0.6: q = q.replace(c, x)
    return q


def setup(r, n):
    vec = lambda k: "[" + ",".join("%.3f" % r.gauss(0, 1) for _ in range(k)) + "]"
    odd, wrong = r.random() < 0.4, r.random() < 0.1
    rows = []
    for i in range(1, n + 1):
        v = "NULL" if odd and r.random() < 0.02 else "'[%s]'" % ",".join("0" * 12) if odd and r.random() < 0.01 else "'%s'" % vec(12)
        rows.append("(%d,%s,%s,'s%d',%s)" % (i, "NULL" if r.random() < 0.02 else r.randint(0, 9), "%.2f" % r.gauss(0, 5), r.randint(0, 30), v))
    return ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b REAL, s TEXT, v %s)" % ("" if wrong else "VECTOR(12)")] + ["INSERT INTO t VALUES " + ",".join(rows[i:i + 1000]) for i in range(0, n, 1000)] + \
        (["UPDATE t SET v = '[1,2,3]' WHERE id = %d" % (n - 5)] if wrong else []) + ["CREATE TABLE d (did INTEGER PRIMARY KEY, name TEXT, w REAL)", "INSERT INTO d VALUES " + ",".join("(%d,'n%d',%.2f)" % (i, i % 4, r.gauss(0, 3)) for i in range(0, 9)), "CREATE TABLE qs (id INTEGER PRIMARY KEY, v VECTOR(12))", "INSERT INTO qs VALUES " + ",".join("(%d,'%s')" % (i, vec(12)) for i in range(1, 10))]


def near(a, b):
    if a == b: return True
    if isinstance(a, float) or isinstance(b, float): return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 1e-13 * max(1, abs(a), abs(b))
    return a == b


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=80)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    total = wrong = failed = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        load = setup(r, a.rows or r.choice([1500, 5000, 20000]))
        asked = [query(r) for _ in range(a.queries)]
        asked = [joined(r, q) if r.random() < 0.35 else q for q in asked]
        text = ";\n".join(load + asked) + ";\n"
        run = lambda env: subprocess.run([a.bin, "--json"], input=text, text=True, capture_output=True, env=dict(os.environ, **env)).stdout.splitlines()[len(load):]
        got, want = run({}), run({"MINIDB_FILTER_SCAN": "rows"})
        if len(got) != len(asked) or len(want) != len(asked):
            print("round %d: %d and %d answers to %d queries" % (i, len(got), len(want), len(asked)))
            wrong += 1
            continue
        for q, x, y in zip(asked, got, want):
            total += 1
            x, y = json.loads(x), json.loads(y)
            failed += not y["ok"]
            if x["ok"] != y["ok"] and " JOIN d ON " in q: continue  # (whether a row without a partner is looked at is the join's affair)
            if x["ok"] != y["ok"] or (x["ok"] and (len(x["rows"]) != len(y["rows"]) or not all(near(m, n) for p, q1 in zip(x["rows"], y["rows"]) for m, n in zip(p, q1)))):
                wrong += 1
                if wrong <= 3: print("round %d: %s\n  blocks %s\n  rows   %s" % (i, q, str(x.get("rows", x))[:300], str(y.get("rows", y))[:300]))
    print("%d queries, %d fail, %d wrong" % (total, failed, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    raise SystemExit(main())
