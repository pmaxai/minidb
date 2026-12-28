#!/usr/bin/env python3
"""Errors in single rows (malformed JSON, abs() of the least integer, a sum too
large): a statement that SQLite answers with an error must be one here, and one
that a guard keeps from such rows (json_valid(m) AND …, CASE WHEN … THEN, IIF)
must not, however rows are found, skipped or tested in blocks. Only shapes that
look at all rows whatever the plan. Tables of 40 to 9000 rows: a build with
small thresholds (tools/few_rows.sh) finds most with the short ones.
usage: tools/probe_errors.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LEAST = -9223372036854775807 - 1


def setup(r, n):
    bad = r.random() < 0.7
    odd = {r.randrange(1, n + 1) for _ in range(r.choice([1, 1, 3]))} if bad else set()
    rows = []
    for i in range(1, n + 1):
        m = '{"k":%d,"s":"%s","a":[%s]}' % (r.randint(0, 20), r.choice(["en", "de", "fr"]), ",".join(str(r.randint(0, 9)) for _ in range(r.randint(0, 3))))
        c, x = r.randint(0, 9), r.randint(-1000, 1000)
        if i in odd:
            m, x, c = r.choice(["{", "{\"k\":", "x"]), LEAST, r.choice([c, 10])
        elif r.random() < 0.02:
            m = None
        rows.append((i, round(r.gauss(0, 50), 2) if r.random() < 0.98 else None, c, m, x, r.randint(1, 30)))
    sql = ["CREATE TABLE t (id INTEGER PRIMARY KEY, b REAL, c INTEGER, m TEXT, x INTEGER, d INTEGER)",
           "CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, w REAL)",
           "INSERT INTO d VALUES " + ",".join("(%d,'n%d',%.2f)" % (i, i % 4, r.gauss(0, 3)) for i in range(1, 31))]
    q = lambda v: "NULL" if v is None else "'%s'" % v if isinstance(v, str) else "(-9223372036854775807 - 1)" if v == LEAST else str(v)
    for k in range(0, n, 500):
        sql.append("INSERT INTO t VALUES " + ",".join("(%s)" % ",".join(q(v) for v in row) for row in rows[k:k + 500]))
    if r.random() < 0.3: sql.append("CREATE INDEX t_d ON t(d)")  # (one on a column of ORDER BY: SQLite stops early)
    return sql


def value(r):
    return r.choice(["json_extract(t.m, '$.k')", "t.m->>'$.k'", "json_extract(t.m, '$.s')", "t.m->>'$.s'", "json_array_length(t.m, '$.a')",
                     "abs(t.x)", "abs(t.x) % 7", "json_type(t.m, '$.a')", "coalesce(t.m->>'$.k', 0) + 1", "lower(t.m->>'$.s')"])


def fails(r):
    v = value(r)
    text = "'$.s'" in v or "type" in v
    how = r.choice(["cmp", "cmp", "cmp", "in", "between", "null", "like"])
    if how == "in": return "%s IN (%s)" % (v, "'en', 'fr'" if text else "1, 2, 3, 4, 7")
    if how == "between": return "%s BETWEEN %s" % (v, "'d' AND 'f'" if text else "3 AND 9")
    if how == "null": return "%s IS NOT NULL" % v
    if how == "like" and text: return "%s LIKE 'e%%'" % v
    return "%s %s %s" % (v, r.choice(["=", "<>", "<", ">", ">="]), "'en'" if text else r.randint(0, 9))


def guarded(r):
    """… and one that rows with such values never come to"""
    p, v = fails(r), value(r)
    g = r.choice(["json_valid(t.m) AND t.x > -2000", "t.x > -2000", "t.x BETWEEN -1000 AND 1000"])
    return r.choice(["%s AND %s" % (g, p), "CASE WHEN %s THEN %s ELSE 0 END" % (g, p), "NOT (%s) OR %s" % (g, p) if "json" not in g else "%s AND %s" % (g, p),
                     "iif(%s, %s, 0) > 2" % (g, v)])


def query(r):
    w = guarded(r) if r.random() < 0.4 else fails(r)
    if r.random() < 0.1 and " AND " not in w: w = "(t.c = 3 OR %s)" % w  # (what comes last may be left out, here also the other way round)
    v, by = value(r), r.choice(["t.b", "t.b DESC", "t.c", "t.c DESC", "t.x"])
    lim, join = r.choice([1, 3, 10, 40]), r.choice(["", "", "", " JOIN d ON d.id = t.d"])
    g = "CASE WHEN t.x > -2000 AND json_valid(t.m) THEN %s END" % v
    e = g if r.random() < 0.4 else v
    return r.choice([
        "SELECT t.id FROM t%s WHERE %s ORDER BY %s, t.id LIMIT %d" % (join, w, by, lim),
        "SELECT t.id FROM t%s WHERE %s ORDER BY %s, t.id LIMIT %d" % (join, w, by, lim),
        "SELECT t.id FROM t%s WHERE %s ORDER BY t.id" % (join, w),
        "SELECT count(*), sum(t.c) FROM t%s WHERE %s" % (join, w),
        "SELECT count(*) FROM t WHERE %s" % w,
        "SELECT t.c, count(*), max(t.b) FROM t%s WHERE %s GROUP BY t.c ORDER BY t.c LIMIT %d" % (join, w, lim),
        "SELECT t.c, max(t.b) FROM t WHERE %s GROUP BY t.c ORDER BY 2 DESC, 1 LIMIT 3" % w,
        "SELECT DISTINCT t.c FROM t WHERE %s ORDER BY 1 LIMIT %d" % (w, lim),
        "SELECT max(%s), count(*) FROM t%s" % (e, join),
        "SELECT count(%s) FROM t" % e,
        "SELECT %s AS e, count(*) FROM t GROUP BY e ORDER BY 1 LIMIT %d" % (e, lim),
        "SELECT DISTINCT %s FROM t ORDER BY 1 LIMIT %d" % (e, lim),
        "SELECT t.id FROM t%s ORDER BY %s, t.id LIMIT %d" % (join, e, lim),
        "SELECT t.c, count(*) FILTER (WHERE %s) FROM t GROUP BY t.c ORDER BY t.c" % w,
        "SELECT id FROM (SELECT t.id, row_number() OVER (PARTITION BY t.c ORDER BY t.b, t.id) AS n FROM t WHERE %s) WHERE n = 1 ORDER BY id" % w,
        "SELECT id FROM (SELECT t.id, row_number() OVER (PARTITION BY t.c ORDER BY %s, t.id) AS n FROM t) WHERE n <= 2 ORDER BY id" % e,
        "SELECT count(*) FROM d WHERE d.id IN (SELECT t.d FROM t WHERE %s)" % w,
        "SELECT d.name, count(*) FROM d JOIN t ON t.d = d.id WHERE %s GROUP BY d.name ORDER BY 1" % w,
        "WITH k AS MATERIALIZED (SELECT t.id, t.c, t.b FROM t WHERE %s) SELECT id FROM k ORDER BY b DESC, id LIMIT %d" % (w, lim),
        "SELECT t.c FROM t WHERE %s UNION SELECT t.d FROM t WHERE t.c = 4 ORDER BY 1 LIMIT %d" % (w, lim),
        "SELECT sum(abs(t.x) + 9223372036854770000) FROM t WHERE t.c < %d" % r.choice([0, 11]),
    ])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    total = failed = wrong = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        load = setup(r, a.rows or r.choice([40, 300, 5000, 9000]))
        asked = [query(r) for _ in range(a.queries)]
        asked += r.sample(asked, len(asked) // 4)  # (again, by then with copies of columns and values)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + asked) + ";\n", text=True, capture_output=True).stdout.splitlines()[len(load):]
        if len(out) != len(asked):
            print("round %d: %d answers to %d queries" % (i, len(out), len(asked)))
            wrong += 1
            continue
        db = sqlite3.connect(":memory:")
        for s in load: db.execute(s)
        for q, x in zip(asked, out):
            total += 1
            x = json.loads(x)
            got = x.get("rows", "error")
            try: want = [list(row) for row in db.execute(q)]
            except sqlite3.Error as ex: want = "error"
            failed += want == "error"
            if got != want:
                wrong += 1
                if wrong <= 6: print("round %d: %s\n  minidb %s\n  sqlite %s" % (i, q, str(x.get("error", {}).get("message", got))[:200], str(want)[:200]))
    print("%d queries, %d fail, %d wrong" % (total, failed, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    raise SystemExit(main())
