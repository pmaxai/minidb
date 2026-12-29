#!/usr/bin/env python3
"""Correlated subqueries of every kind, each run for 20,000 rows over a table of
300: what a run allocates has to go with it, or a statement over a large
table fills the memory. The peak of the process per kind (at most --most
MB), and the answer against sqlite3.

    python3 tools/probe_memory.py [--bin ./minidb] [--most 60] [--rows 20000]
"""
import argparse
import json
import random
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


# … and searches, on tables that count as large (SQLite has no vectors: what counts is the memory)
SEARCHES = {
    "nearest per row": "SELECT sum((SELECT e.id FROM e ORDER BY vec_distance_l2(e.v, q.v) LIMIT 1)) FROM e q WHERE q.id < 200",
    "nearest of tenant": "SELECT sum((SELECT e.id FROM e JOIN dd ON dd.id = e.doc WHERE dd.tenant = q.id % 20 ORDER BY vec_distance_l2(e.v, q.v) LIMIT 1)) FROM e q WHERE q.id < 200",
    "nearest doc by group": "SELECT sum((SELECT doc FROM e GROUP BY doc ORDER BY min(vec_distance_l2(e.v, q.v)) LIMIT 1)) FROM e q WHERE q.id < 200",
    "nearest doc of tenant": "SELECT sum((SELECT e.doc FROM e JOIN dd ON dd.id = e.doc WHERE dd.tenant = q.id % 20 GROUP BY e.doc ORDER BY min(vec_distance_l2(e.v, q.v)) LIMIT 1)) FROM e q WHERE q.id < 200",
    "IN nearest": "SELECT count(*) FROM e q WHERE q.id < 200 AND q.doc IN (SELECT doc FROM e WHERE e.id <> q.id ORDER BY vec_distance_l2(e.v, q.v) LIMIT 5)",
    "row_number": "SELECT sum((SELECT max(id) FROM (SELECT id, row_number() OVER (PARTITION BY doc ORDER BY vec_distance_l2(e.v, q.v)) AS r FROM e WHERE lang = q.lang) WHERE r = 1)) FROM e q WHERE q.id < 100",
    "keyword": "SELECT sum((SELECT rowid FROM ft WHERE ft MATCH 'word' || (q.id % 50) ORDER BY rank LIMIT 1)) FROM e q WHERE q.id < 200",
    "keyword, join": "SELECT sum((SELECT e.doc FROM ft JOIN e ON e.id = ft.rowid WHERE ft MATCH 'word' || (q.id % 50) AND e.lang = q.lang ORDER BY rank LIMIT 1)) FROM e q WHERE q.id < 200",
    "hybrid": "SELECT sum((SELECT e.id FROM ft JOIN e ON e.id = ft.rowid WHERE ft MATCH 'word' || (q.id % 50) ORDER BY rank * 0.5 + vec_distance_l2(e.v, q.v) LIMIT 1)) FROM e q WHERE q.id < 200",
    "within": "SELECT sum((SELECT count(*) FROM e WHERE vec_distance_l2(e.v, q.v) < 3.5)) FROM e q WHERE q.id < 200",
    "within, join": "SELECT sum((SELECT count(DISTINCT dd.tenant) FROM e JOIN dd ON dd.id = e.doc WHERE vec_distance_l2(e.v, q.v) < 3.5)) FROM e q WHERE q.id < 200",
    "exists within": "SELECT count(*) FROM e q WHERE q.id < 200 AND EXISTS (SELECT 1 FROM e WHERE e.doc <> q.doc AND vec_distance_l2(e.v, q.v) < 2.5)",
    "two joins": "SELECT sum((SELECT count(*) FROM e JOIN dd ON dd.id = e.doc JOIN o ON o.id = dd.tenant WHERE e.lang = q.lang AND dd.id > q.id)) FROM e q WHERE q.id < 200",
    "left join": "SELECT sum((SELECT count(o.id) FROM e LEFT JOIN o ON o.id = e.doc WHERE e.lang = q.lang AND e.id > q.id)) FROM e q WHERE q.id < 200",
    "full join": "SELECT sum((SELECT count(o.id) FROM e FULL JOIN o ON o.id = e.doc AND e.id > q.id)) FROM e q WHERE q.id < 200",
    "distinct join": "SELECT sum((SELECT count(*) FROM (SELECT DISTINCT dd.tenant, e.lang FROM e JOIN dd ON dd.id = e.doc WHERE e.id > q.id))) FROM e q WHERE q.id < 200",
    "group join": "SELECT sum((SELECT max(n) FROM (SELECT dd.tenant, count(*) AS n FROM e JOIN dd ON dd.id = e.doc WHERE e.id > q.id GROUP BY dd.tenant))) FROM e q WHERE q.id < 200",
    "order join": "SELECT sum((SELECT e.id FROM e JOIN dd ON dd.id = e.doc WHERE e.id > q.id ORDER BY dd.tenant, e.id DESC LIMIT 1)) FROM e q WHERE q.id < 200",
    "with": "SELECT sum((WITH w AS (SELECT * FROM e WHERE lang = q.lang) SELECT count(*) FROM w JOIN dd ON dd.id = w.doc WHERE dd.tenant = q.id % 20)) FROM e q WHERE q.id < 200",
    "except": "SELECT sum((SELECT count(*) FROM (SELECT doc FROM e WHERE lang = q.lang EXCEPT SELECT id FROM dd WHERE tenant = q.id % 20))) FROM e q WHERE q.id < 200",
    "not in": "SELECT sum((SELECT count(*) FROM e WHERE doc NOT IN (SELECT id FROM dd WHERE tenant = q.id % 20))) FROM e q WHERE q.id < 200",
    "recursive": "SELECT sum((WITH RECURSIVE r(i) AS (SELECT q.id UNION ALL SELECT i + 1 FROM r WHERE i < q.id + 500) SELECT count(*) FROM r)) FROM e q WHERE q.id < 200",
    "json_each join": "SELECT sum((SELECT count(*) FROM json_each('[1,2,' || q.id || ']') j JOIN e ON e.doc = j.value)) FROM e q WHERE q.id < 2000",
    "having": "SELECT sum((SELECT count(*) FROM (SELECT doc FROM e WHERE lang <> q.lang GROUP BY doc HAVING count(*) > 2))) FROM e q WHERE q.id < 200",
    "window join": "SELECT sum((SELECT max(r) FROM (SELECT rank() OVER (PARTITION BY dd.tenant ORDER BY e.id) AS r FROM e JOIN dd ON dd.id = e.doc WHERE e.lang = q.lang))) FROM e q WHERE q.id < 100",
    "no partner": "SELECT sum((SELECT max(e.id + q.id) FROM e LEFT JOIN o ON o.id = e.doc WHERE o.id IS NULL UNION SELECT q.doc ORDER BY 1 LIMIT 1)) FROM e q WHERE q.id < 200",
}


def search_setup():
    r = random.Random(5)
    rows = ("(%d, %d, '%s', '[%s]')" % (i, i // 4, r.choice(["en", "de", "fr"]), ",".join("%.3f" % r.gauss(0, 1) for _ in range(16))) for i in range(1, 8001))
    return ["CREATE TABLE o (id INTEGER PRIMARY KEY, x INT)", "INSERT INTO o VALUES (1, 2), (3, 4), (5, 6), (17, 1)",
            "CREATE TABLE e (id INTEGER PRIMARY KEY, doc INT, lang TEXT, v VECTOR(16))", "INSERT INTO e VALUES " + ", ".join(rows), "CREATE INDEX e_doc ON e(doc)",
            "CREATE TABLE dd (id INTEGER PRIMARY KEY, tenant INT, title TEXT)", "INSERT INTO dd SELECT DISTINCT doc, doc % 20, 'title ' || doc FROM e",
            "CREATE VIRTUAL TABLE ft USING fts5(body)", "INSERT INTO ft(rowid, body) SELECT id, lang || ' word' || (id % 50) || ' x' || (id % 7) FROM e"]


def run(binary, setup, q):
    """(the answer, the peak in MB, how much the query added to it, seconds)"""
    p = subprocess.Popen([binary, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    status = lambda name: int([x for x in open("/proc/%d/status" % p.pid) if x.startswith(name)][0].split()[1]) // 1024
    p.stdin.write(";\n".join(setup) + ";\n")
    p.stdin.flush()
    for _ in setup:
        p.stdout.readline()
    before, t = status("VmRSS"), time.time()
    p.stdin.write(q + ";\n")
    p.stdin.flush()
    got = json.loads(p.stdout.readline())
    t, peak = time.time() - t, status("VmHWM")
    p.stdin.close()
    p.wait()
    return got, peak, peak - before, t


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=0, help="not used")
    ap.add_argument("--most", type=int, default=60)
    ap.add_argument("--more", type=int, default=6, help="MB that 200 runs of a search may add")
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
        got, peak, _, t = run(a.bin, setup, q)
        wrong = got.get("rows") != [list(x) for x in db.execute(q)]
        if wrong or peak > a.most or a.show:
            print("%-24s %5d MB %6.2f s%s" % (name, peak, t, " WRONG " + str(got)[:200] if wrong else ""))
        bad += wrong or peak > a.most
    setup = search_setup()
    for name, q in SEARCHES.items():
        got, _, more, t = run(a.bin, setup, q)
        if not got["ok"] or more > a.more or a.show:
            print("%-24s + %3d MB %6.2f s%s" % (name, more, t, "" if got["ok"] else " WRONG " + str(got)[:200]))
        bad += not got["ok"] or more > a.more
    print("%d kinds, %d wrong" % (len(KINDS) + len(SEARCHES), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
