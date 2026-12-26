#!/usr/bin/env python3
"""Conditions in joins (joinearly.c: tested as soon as their tables have a
row) against sqlite3: joins of 2 to 4 tables without and with equalities,
LEFT, RIGHT and FULL ones, in WHERE and ON terms on one table, on several,
on none: operators, functions, LIKE, IN, BETWEEN and ranges between columns (joinrange.c), OR, NULL tests, CASE,
subqueries (correlated or not, EXISTS, IN). Rows are compared as a set, or
as a list under a full ORDER BY. Exit 1 on a wrong answer.

usage: tools/probe_join_filters.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def term(r, ts, depth=0):
    """a condition on some of the tables ts"""
    t, u = r.choice(ts), r.choice(ts)
    n, m = r.randint(-2, 12), r.randint(0, 12)
    one = [
        "%s.a %s %d" % (t, r.choice(["=", "<", ">", "<>", ">=", "IS", "IS NOT"]), n), "%s.id %% %d = %d" % (t, r.randint(2, 9), r.randint(0, 3)),
        "%s.s LIKE '%s'" % (t, r.choice(["%1%", "w2%", "%", "W_"])), "%s.a IN (%d, %d, NULL)" % (t, n, m), "%s.a NOT IN (%d, %d)" % (t, n, m),
        "%s.b BETWEEN %d AND %d" % (t, min(n, m), max(n, m)), "%s.a IS NULL" % t, "%s.b IS NOT NULL" % t, "length(%s.s) = %d" % (t, r.randint(2, 3)),
        "abs(%s.a - 5) < %d" % (t, r.randint(1, 5)), "coalesce(%s.a, 3) = %d" % (t, r.randint(1, 5)), "%s.a" % t, "NOT %s.b" % t,
        "CASE WHEN %s.a > 4 THEN %s.b ELSE 1 END" % (t, u), "%d = %d" % (r.randint(0, 9) > 0, 1), "%s.s > 'w3'" % t, "%s.a = 'x'" % t]
    two = ["%s.id <> %s.id" % (t, u), "%s.a < %s.b" % (t, u), "%s.a + %s.a > %d" % (t, u, m), "%s.s = %s.s" % (t, u), "%s.a = %s.a" % (t, u), "%s.id = %s.b" % (t, u),
           "%s.a IS NOT %s.a" % (t, u), "%s.id > %s.id + 1" % (t, u), "substr(%s.s, 2) = %s.a" % (t, u),
           "%s.id BETWEEN %s.id AND %s.id + %d" % (t, u, u, r.randint(0, 3)), "%s.a BETWEEN %s.b - 1 AND %s.b" % (t, u, u), "%s.a BETWEEN %s.a AND %s.b" % (t, u, u), "%s.b > %s.id AND %s.b <= %s.id + 2" % (t, u, t, u),
           "%s.b < %s.b AND %s.b >= %s.a" % (t, u, t, u), "%s.s >= %s.s AND %s.s < %s.s || '2'" % (t, u, t, u), "%s.id >= %s.a * 1.5" % (t, u), "%s.id < %s.s" % (t, u), "%s.s > %s.a" % (t, u),
           "%s.a >= %s.s AND %s.a <= %s.id" % (t, u, t, u), "%s.b BETWEEN %s.s AND '%d'" % (t, u, m), "%s.id NOT BETWEEN %s.a AND %s.b" % (t, u, u), "%s.id > abs(%s.a - 6) AND %s.id < 9" % (t, u, t)]
    k = r.random()
    if depth == 0 and len(ts) > 1 and r.random() < 0.08:  # a join written in every side of an OR
        c = [(t + "." + r.choice(["a", "id", "b", "s"]), r.choice([u + "." + r.choice(["a", "id", "b", "s"]), str(m)])) for _ in range(r.choice([1, 1, 2]))]
        def side():
            ands = [" = ".join(r.sample(x, 2)) for x in c] + [term(r, ts, 2) for _ in range(r.choice([0, 1, 1, 2]))]
            return "(%s)" % " AND ".join(r.sample(ands, len(ands)))
        return "(%s)" % " OR ".join(side() for _ in range(r.choice([2, 2, 3])))
    if depth < 2 and k < 0.12:
        return "(%s OR %s)" % (term(r, ts, depth + 1), term(r, ts, depth + 1))
    if depth < 2 and k < 0.16:
        return "NOT (%s AND %s)" % (term(r, ts, depth + 1), term(r, ts, depth + 1))
    if 0.16 <= k < 0.22 and len(ts) > 1:
        return r.choice(two[-13:])
    if k < 0.30:
        x = r.choice(["p", "q"])
        return r.choice([
            "%s.a IN (SELECT a FROM %s)" % (t, x), "%s.id IN (SELECT b FROM %s WHERE a > %d)" % (t, x, n), "%s.b NOT IN (SELECT a FROM %s WHERE a IS NOT NULL)" % (t, x),
            "EXISTS (SELECT 1 FROM %s z WHERE z.a = %s.a)" % (x, t), "NOT EXISTS (SELECT 1 FROM %s z WHERE z.a = %s.a AND z.id > %s.b)" % (x, t, u),
            "(SELECT count(*) FROM %s z WHERE z.b = %s.b) > %d" % (x, t, r.randint(0, 3)), "(SELECT max(a) FROM %s) > %s.a" % (x, t),
            "%s.a = (SELECT min(z.a) FROM %s z WHERE z.id > %s.id)" % (t, x, u)])
    return r.choice(one if len(ts) == 1 or r.random() < 0.65 else two)


def query(r, right):
    n = r.choice([2, 2, 2, 3, 3, 4])
    names = ["t%d" % i for i in range(n)]
    frm = "%s t0" % r.choice("pq")
    for i in range(1, n):
        kind = r.choice(["JOIN", "JOIN", "LEFT JOIN", ", "] + (["RIGHT JOIN", "FULL JOIN"] if right and i == n - 1 else []))
        t = r.choice("pq")
        if kind == ", ":
            frm += ", %s t%d" % (t, i)
            continue
        on = [term(r, names[:i + 1]) for _ in range(r.choice([1, 1, 2, 3]))]
        if r.random() < 0.4:
            on.append("t%d.%s = t%d.%s" % (i, r.choice(["a", "id", "b", "s"]), r.randrange(i), r.choice(["a", "id", "b", "s"])))
        r.shuffle(on)
        frm += " %s %s t%d ON %s" % (kind, t, i, " AND ".join(on))
    where = [term(r, names) for _ in range(r.choice([0, 1, 1, 2, 3]))]
    ids = ", ".join(x + ".id" for x in names)
    q = "FROM " + frm + (" WHERE " + " AND ".join(where) if where else "")
    k = r.random()
    if k < 0.5:
        return "SELECT %s %s" % (ids, q), False
    if k < 0.7:
        return "SELECT %s %s ORDER BY %s LIMIT %d" % (ids, q, ids, r.choice([1, 7, 50])), True
    if k < 0.85:
        return "SELECT count(*), sum(t0.id), sum(t1.id), min(t%d.a) %s" % (n - 1, q), True
    return "SELECT t0.a, count(*), count(t1.id), max(t%d.b) %s GROUP BY t0.a ORDER BY t0.a" % (n - 1, q), True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    total = wrong = errors = skipped = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        stmts = []
        for t in "pq":
            n = r.choice([3, 20, 40, 90, 90, 300])
            stmts.append("CREATE TABLE %s (id INTEGER PRIMARY KEY, a INT, b %s, s TEXT)" % (t, r.choice(["INT", "REAL", ""])))
            val = lambda: r.choice(["NULL"] + [str(r.randint(0, 11))] * 9)
            stmts.append("INSERT INTO %s VALUES " % t + ", ".join("(%d, %s, %s, 'w%d')" % (i, val(), val(), r.randint(0, 14)) for i in range(1, n + 1)))
            if r.random() < 0.4:
                stmts.append("CREATE INDEX %s_x ON %s (%s)" % (t, t, r.choice(["a", "b", "s", "a, b"])))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in stmts:
            db.execute(s)
        qs, want = [], []
        for _ in range(a.queries):
            q, full = query(r, sqlite3.sqlite_version_info >= (3, 39))
            steps = [0]
            def late():
                steps[0] += 1
                return steps[0] > 300
            db.set_progress_handler(late, 10000)
            try:
                want.append([list(x) for x in db.execute(q)])
                qs.append((q, full))
            except sqlite3.Error:
                skipped += 1
        out = subprocess.run([a.bin, "--json"], input=";\n".join(stmts + [q for q, _ in qs]) + ";\n", capture_output=True, text=True)
        got = [json.loads(x) for x in out.stdout.splitlines()][len(stmts):]
        if len(got) != len(qs) or out.returncode:
            print("seed %d: %d of %d answers, exit %d\n%s" % (seed, len(got), len(qs), out.returncode, out.stderr[-1500:]))
            wrong += 1
        for (q, full), g, w in zip(qs, got, want):
            total += 1
            rows = g.get("rows")
            order = (lambda x: x) if full else (lambda x: sorted(x, key=repr))
            if rows is None:
                errors += 1
            if rows is None or order(rows) != order(w):
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, str(w)[:200], str(rows if rows is not None else g)[:200]))
    print("%d queries (%d too slow for sqlite3), %d wrong, %d errors" % (total, skipped, wrong, errors))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
