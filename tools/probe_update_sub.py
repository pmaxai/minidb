#!/usr/bin/env python3
"""UPDATEs whose SET expressions read the table being updated (correlated
and uncorrelated subqueries: count/sum/max/min over rows before or after
the current one, EXISTS, IN) against Python's sqlite3: SQLite computes
each row's new values with the rows updated before it already in place
(WHERE is decided first). After every statement the whole table is
compared, and whether it failed. Exit 1 on a difference.

usage: tools/probe_update_sub.py [--bin ./minidb] [--seed 1] [--statements 200]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--statements", type=int, default=200)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    r = random.Random(a.seed)
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c REAL);",
             "CREATE INDEX t_a ON t (a);", "CREATE TABLE o (id INTEGER PRIMARY KEY, x INTEGER);",
             "INSERT INTO o VALUES (1, 3), (2, 5), (3, 7), (4, 3);",
             "CREATE VIEW g AS SELECT a, count(*) AS n, max(c) AS m, min(id) AS i FROM t GROUP BY a;",
             "CREATE VIEW h AS SELECT n, sum(i) AS s FROM g GROUP BY n;", "CREATE VIEW p AS SELECT id, a FROM t WHERE a > 0;"]
    vals = []
    for i in range(1, 31):
        vals.append(f"({i}, {r.choice(['NULL', str(r.randint(-5, 20))])}, '{r.choice('xyz')}{r.randint(0, 3)}', "
                    f"{r.choice(['NULL', repr(round(r.uniform(-3, 3), 2))])})")
    setup.append("INSERT INTO t VALUES " + ", ".join(vals) + ";")
    subs = [
        "(SELECT count(*) FROM t AS u WHERE u.a < t.a)",
        "(SELECT max(a) FROM t)",
        "(SELECT sum(a) FROM t AS u WHERE u.id < t.id)",
        "(SELECT min(u.a) FROM t AS u WHERE u.b = t.b)",
        "(SELECT count(*) FROM t AS u WHERE u.a > t.a AND u.id <> t.id)",
        "(SELECT a FROM t AS u WHERE u.id = t.id + 1)",
        "(SELECT a FROM t AS u WHERE u.id = t.id - 1)",
        "(SELECT avg(c) FROM t)",
        "(SELECT total(c) FROM t AS u WHERE u.c < t.c)",
        "(EXISTS (SELECT 1 FROM t AS u WHERE u.a = t.a + 1))",
        "(t.a IN (SELECT a + 1 FROM t))",
        "(SELECT group_concat(b, '') FROM t AS u WHERE u.id BETWEEN t.id - 1 AND t.id + 1)",
        # read through views and subqueries that are not folded into the query: in step with it if they are its first loop
        "(SELECT n FROM g WHERE g.a = t.a)",
        "(SELECT max(g.i) FROM g WHERE g.a < t.a)",
        "(SELECT sum(q.n) FROM (SELECT a, count(*) AS n FROM t GROUP BY a) AS q WHERE q.a >= t.a)",
        "(SELECT count(*) FROM g JOIN o ON o.x = g.n WHERE g.a <= t.a)",
        "(SELECT count(*) FROM o LEFT JOIN g ON o.x = g.a AND g.i > t.id)",
        "(SELECT s FROM h WHERE h.n = t.a % 4)",
        "(SELECT max(n) FROM g)",
        "(SELECT count(*) FROM p WHERE p.a < t.a)",
        "(SELECT count(*) FROM g AS g1 JOIN g AS g2 ON g1.a = g2.a + 1 WHERE g1.i < t.id)",
        "(SELECT q.a FROM (SELECT DISTINCT a FROM t WHERE a IS NOT NULL ORDER BY a DESC LIMIT 5) AS q WHERE q.a < t.a LIMIT 1)",
        "(WITH w AS (SELECT a, count(*) AS n FROM t GROUP BY a) SELECT n FROM w WHERE w.a = t.a)",
        "(SELECT count(*) FROM (SELECT a FROM t WHERE id < 9 UNION SELECT x FROM o) AS q WHERE q.a > t.a)",
        "(EXISTS (SELECT 1 FROM g WHERE g.a = t.a + 1 AND g.n > 1))",
        "(t.a IN (SELECT n FROM g WHERE g.a < t.id))",
    ]
    stmts = []
    for _ in range(a.statements):
        col = r.choice(["a", "a", "b", "c"])
        sub = r.choice(subs)
        if col == "a":
            e = r.choice([f"{sub}", f"a + {sub}", f"coalesce({sub}, 0) - a", f"{sub} % 7"])
        elif col == "b":
            e = r.choice([f"b || {sub}", f"CAST({sub} AS TEXT)"])
        else:
            e = r.choice([f"c + {sub}", f"{sub} * 0.5"])
        where = r.choice(["", " WHERE id % 2 = 0", " WHERE a > 3", " WHERE b LIKE 'x%'", " WHERE id > 20",
                          f" WHERE a = {r.randint(-5, 20)}"])
        # (undone, so that one difference does not make others)
        stmts += ["BEGIN;", f"UPDATE t SET {col} = {e}{where};", "SELECT * FROM t ORDER BY id;", "ROLLBACK;"]
        if r.random() < 0.3:
            stmts.append(f"UPDATE t SET a = {r.randint(-5, 20)}, c = {round(r.uniform(-3, 3), 2)} WHERE id % {r.randint(5, 11)} = {r.randint(0, 5)};")
        if r.random() < 0.15:
            stmts.append(f"INSERT INTO t (a, b, c) VALUES ({r.randint(-5, 20)}, 'n', {round(r.uniform(-3, 3), 2)});")
        stmts.append("SELECT * FROM t ORDER BY id;")
    inp = "\n".join(setup + stmts) + "\n"
    out = subprocess.run([a.bin, "--json"], input=inp, capture_output=True, text=True, timeout=600).stdout.splitlines()
    out = out[len(setup):]
    db = sqlite3.connect(":memory:", isolation_level=None)
    for s in setup:
        db.execute(s)
    bad = 0
    for s, o in zip(stmts, out):
        g = json.loads(o)
        try:
            want = [list(x) for x in db.execute(s.rstrip(";"))]
            ok = True
        except sqlite3.Error:
            want, ok = None, False
        if ok != g.get("ok"):
            bad += 1
            print("FAIL/OK DIFF", s, g)
            continue
        if ok and "rows" in g:
            got = g["rows"]
            same = len(want) == len(got) and all(
                len(x) == len(y) and all(
                    (abs(p - q) <= 1e-9 * max(1, abs(p)) if isinstance(p, float) and isinstance(q, (int, float))
                     else p == q) for p, q in zip(x, y)) for x, y in zip(want, got))
            if not same:
                bad += 1
                if bad <= a.show:
                    print("DIFF after", prev)
                    print("   sqlite", want[:8])
                    print("   minidb", got[:8])
        prev = s
    print(f"{len(stmts)} statements, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
