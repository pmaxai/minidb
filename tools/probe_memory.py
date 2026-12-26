#!/usr/bin/env python3
"""Correlated subqueries of every kind, each run for 20,000 rows over a table of
300: what a run allocates has to go with it, or a statement over a large
table fills the memory. The peak of the process per kind (at most --most
MB), and the answer against sqlite3.

    python3 tools/probe_memory.py [--bin ./minidb] [--most 60] [--rows 20000]
"""
import argparse
import json
import sqlite3
import subprocess
import sys
import time

KINDS = {
    "IN, UNION ALL": "SELECT count(*) FROM t WHERE b NOT IN (SELECT k FROM s UNION ALL SELECT v + t.id FROM s)",
    "IN, UNION": "SELECT count(*) FROM t WHERE b NOT IN (SELECT k FROM s UNION SELECT v + t.id FROM s)",
    "IN": "SELECT count(*) FROM t WHERE b NOT IN (SELECT v + t.id FROM s)",
    "IN, few": "SELECT count(*) FROM t WHERE b NOT IN (SELECT v + t.id FROM s WHERE k < 20)",
    "IN, texts": "SELECT count(*) FROM t WHERE b || '' NOT IN (SELECT (v + t.id) || '' FROM s WHERE k < 40)",
    "IN, GROUP BY": "SELECT count(*) FROM t WHERE b NOT IN (SELECT v + t.id FROM s GROUP BY v)",
    "IN, DISTINCT": "SELECT count(*) FROM t WHERE b NOT IN (SELECT DISTINCT v + t.id FROM s)",
    "UNION ALL … LIMIT 1": "SELECT sum((SELECT k + t.id FROM s UNION ALL SELECT v FROM s ORDER BY 1 LIMIT 1)) FROM t",
    "UNION, a join": "SELECT sum((SELECT k + t.id FROM s LEFT JOIN o ON o.id = s.k WHERE o.id IS NULL UNION SELECT v FROM s WHERE k < 9 ORDER BY 1 DESC LIMIT 1)) FROM t",
    "EXCEPT": "SELECT sum((SELECT count(*) FROM (SELECT k FROM s EXCEPT SELECT v + t.a FROM s))) FROM t",
    "FROM (SELECT DISTINCT)": "SELECT sum((SELECT count(*) FROM (SELECT DISTINCT v + t.id AS q FROM s) WHERE q > 3)) FROM t",
    "FROM (… GROUP BY) JOIN": "SELECT sum((SELECT sum(n) FROM (SELECT v, count(*) AS n FROM s WHERE k > t.a GROUP BY v) q JOIN o ON o.id = q.v)) FROM t",
    "window": "SELECT sum((SELECT max(r) FROM (SELECT row_number() OVER (ORDER BY v + t.id) AS r FROM s))) FROM t",
    "ORDER BY": "SELECT sum((SELECT v + t.id FROM s ORDER BY (v + t.id) % 7, k LIMIT 1)) FROM t",
    "group_concat": "SELECT sum(length((SELECT group_concat(v + t.id) FROM s WHERE k < 60))) FROM t",
    "json_each": "SELECT sum((SELECT count(*) FROM json_each('[1,2,' || t.id || ']') WHERE value > 1)) FROM t",
    "EXISTS, UNION ALL": "SELECT count(*) FROM t WHERE EXISTS (SELECT 1 FROM s WHERE k = t.b UNION ALL SELECT 1 FROM s WHERE v = t.b - 5)",
}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=0, help="not used")
    ap.add_argument("--most", type=int, default=60)
    ap.add_argument("--rows", type=int, default=20000)
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b INT)", "CREATE TABLE s (k INT, v INT)", "CREATE TABLE o (id INTEGER PRIMARY KEY, x INT)",
             "INSERT INTO t WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < %d) SELECT i, i %% 300, i * 7 %% 20000 FROM g" % a.rows,
             "INSERT INTO s WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 300) SELECT i, i % 30 FROM g",
             "INSERT INTO o VALUES (1, 2), (3, 4), (5, 6), (17, 1)"]
    db = sqlite3.connect(":memory:")
    for s in setup:
        db.execute(s)
    bad = 0
    for name, q in KINDS.items():
        p = subprocess.Popen([a.bin, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        t = time.time()
        p.stdin.write(";\n".join(setup + [q]) + ";\n")
        p.stdin.flush()
        got = [json.loads(p.stdout.readline()) for _ in range(len(setup) + 1)][-1]
        t = time.time() - t
        peak = int([x for x in open("/proc/%d/status" % p.pid) if x.startswith("VmHWM")][0].split()[1]) // 1024
        p.stdin.close()
        p.wait()
        wrong = got.get("rows") != [list(x) for x in db.execute(q)]
        if wrong or peak > a.most or a.show:
            print("%-24s %5d MB %6.2f s%s" % (name, peak, t, " WRONG " + str(got)[:200] if wrong else ""))
        bad += wrong or peak > a.most
    print("%d kinds, %d wrong" % (len(KINDS), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
