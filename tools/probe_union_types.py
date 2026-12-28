#!/usr/bin/env python3
"""Columns of recursions and compounds in FROM (WITH, views, subqueries) whose
selects give different types: their affinity decides comparisons, joins, IN,
and whether an integer comes out as a real (SQLite: all selects of the
compound decide it together). (Known: no condition goes into VALUES, nor is
one on a column that is a subquery told to a compound; SQLite does both.) Random selects over tables of all types, vs
sqlite3; 1 and 1.0 are different here.

usage: tools/probe_union_types.py [--bin ./minidb] [--seed 1] [--rounds 4] [--queries 1000]"""
import argparse
import json
import os
import random
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from two_sqlites import both  # noqa: E402

TYPES = ["INTEGER", "TEXT", "REAL", "NUMERIC", "BLOB", "", "VARCHAR(9)", "TEXT COLLATE NOCASE"]
LITERALS = ["1", "'1'", "1.0", "NULL", "X'31'", "'a'", "2", "0"]
OF_TABLE = ["t.id", "t.up", "t.name", "t.v", "+t.id", "CAST(t.id AS TEXT)", "CAST(t.id AS REAL)", "upper(t.name)", "CASE WHEN 1 THEN t.v END", "t.v COLLATE NOCASE"] + LITERALS
OF_BOTH = ["t.id", "t.up", "t.name", "t.v", "r.a", "r.b", "r.n", "r.n + 1", "r.a || ''", "+t.id", "CAST(t.id AS TEXT)", "CAST(r.a AS INTEGER)", "upper(t.name)", "abs(r.n)", "(SELECT t.v)",
           "CASE WHEN r.n THEN t.id ELSE 'x' END", "coalesce(t.v, r.b)", "t.v COLLATE NOCASE", "CAST(r.b AS REAL)"] + LITERALS


def tables(r):
    out = []
    for k in range(6):
        out.append("CREATE TABLE t%d(id %s, up %s, name %s, v %s)" % ((k,) + tuple(r.choice(TYPES) for _ in range(4))))
        out.append("INSERT INTO t%d VALUES (1,NULL,'root',1),(2,1,'a','2'),(3,1,'B',2.0),(4,2,'c','x'),('5',4,'D',NULL),(6,'5','e',X'36'),('x',6,'f','07')" % k)
    return out


def select(r, k, lead=True):
    p = r.random() + (0 if lead else 0.1)
    if p < 0.15:
        return "SELECT %s, %s, 0" % (r.choice(LITERALS), r.choice(LITERALS))
    if p < 0.25 and lead:
        return "VALUES (%s, %s, 0)" % (r.choice(LITERALS), r.choice(LITERALS))
    a = "t.id" if r.random() < 0.4 else r.choice(OF_TABLE)
    return "SELECT %s, %s, 0 FROM t%d t WHERE %s" % (a, r.choice(OF_TABLE), k, r.choice(["t.id = 1", "t.up IS NULL", "t.id < 3", "t.name = 'a'", "t.id = 3"]))


def query(r):
    k = r.randrange(6)
    q = r.choice(["SELECT typeof(a), a, typeof(b), b, n FROM r", "SELECT count(*) FROM r WHERE a = 1", "SELECT count(*) FROM r WHERE b = '2'", "SELECT t.name, r.n FROM r JOIN t%d t ON t.id = r.a" % k,
                  "SELECT t.name, r.n FROM r JOIN t%d t ON r.b = t.v" % k, "SELECT a = '1', a < 'b', b >= 2, a IN ('1', 2), b BETWEEN 1 AND '3' FROM r", "SELECT DISTINCT b FROM r ORDER BY b",
                  "SELECT max(a), min(b) FROM r", "SELECT a, count(*) FROM r GROUP BY a", "SELECT x.a, y.b FROM r x JOIN r y ON x.a = y.b", "SELECT a FROM r UNION SELECT id FROM t%d" % k,
                  "SELECT * FROM r WHERE a IN (SELECT id FROM t%d)" % k, "SELECT * FROM r WHERE a = (SELECT max(id) FROM t%d)" % k, "SELECT a / 2, b || '' FROM r", "SELECT sum(a), group_concat(b) FROM r",
                  "SELECT a FROM r WHERE a > 1 ORDER BY a LIMIT 3", "SELECT id IN (SELECT a FROM r) FROM t%d" % k,
                  "SELECT * FROM (SELECT n, b >= 2 AS c FROM r) WHERE c", "SELECT x.n, x.c FROM (SELECT n, a > 1 AS c, b FROM r) x JOIN t%d t ON t.id = x.b AND x.c" % k, "SELECT * FROM r WHERE a > 1 OR b = '2'",
                  "SELECT * FROM (SELECT b AS z, n FROM r) WHERE z >= 2 OR z = '1'", "SELECT * FROM r WHERE NOT (a < 2 OR b > '1')", "SELECT * FROM r WHERE coalesce(a, b) = 2", "SELECT * FROM r WHERE a = b",
                  "SELECT * FROM (SELECT a AS b, b AS a FROM r) WHERE a LIKE '2' OR b IS NULL"])
    p = r.random()
    first = select(r, k, p < 0.6)
    if r.random() < 0.15:
        first += " UNION ALL " + select(r, k, p < 0.6)
    if p < 0.6:
        a = "t.id" if r.random() < 0.5 else r.choice(OF_BOTH)
        step = "SELECT %s, %s, r.n + 1 FROM t%d t JOIN r ON %s WHERE r.n < 4%s" % (a, r.choice(OF_BOTH), k, r.choice(["t.up = r.a", "t.up = r.a", "t.up IS r.a", "r.a = t.up", "t.id = r.b", "t.up = r.b"]),
                                                                                r.choice([""] * 4 + [" LIMIT 9", " ORDER BY 1"]))
        return "WITH RECURSIVE r(a, b, n) AS (%s %s %s) %s" % (first, r.choice(["UNION ALL", "UNION"]), step, q)
    body = "%s %s %s%s" % (first, r.choice(["UNION ALL", "UNION ALL", "UNION", "EXCEPT", "INTERSECT"]), select(r, k, False), r.choice(["", "", "", " LIMIT 5"]))
    if p < 0.8:
        return "WITH r(a, b, n) AS %s(%s) %s" % (r.choice(["", "", "MATERIALIZED ", "NOT MATERIALIZED "]), body, q)
    if "FROM t" not in body.split(" UNION")[0] or body.startswith("VALUES"):
        return "WITH r(a, b, n) AS (%s) %s" % (body, q)
    named = re.sub(r"^SELECT (.*?), ([^,]*(?:\([^()]*\)[^,]*)?), 0 ", r"SELECT \1 AS a, \2 AS b, 0 AS n ", body, count=1)
    return q.replace("FROM r x JOIN r y", "FROM (%s) x JOIN (%s) y" % (named, named)).replace("FROM r", "FROM (%s) r" % named)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--queries", type=int, default=1000)
    args = ap.parse_args()
    bad = versions = 0
    key = lambda row: json.dumps(row, sort_keys=True)
    cut = lambda rows: sorted(key([round(v, 9) if isinstance(v, float) else v for v in row]) for row in rows)
    for rnd in range(args.rounds):
        r = random.Random("%d/%d" % (args.seed, rnd))
        made = tables(r)
        qs = [query(r) for _ in range(args.queries)]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(made + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(made + qs):
            print("PROBLEM: %d answers for %d statements" % (len(out), len(made + qs)))
            return 1
        shown = 0
        for q, line, (new, old) in list(zip(made + qs, out, both(made + qs)))[len(made):]:
            m = json.loads(line)
            got = m.get("rows") if m["ok"] else None
            new, old = [None if isinstance(x, str) else x for x in (new, old)]
            if (new is None) == (got is None) and (new is None or cut(new) == cut(got)):
                continue
            if (new is None) != (old is None) or (new is not None and cut(new) != cut(old)):
                versions += 1
                continue
            bad += 1
            shown += 1
            if shown <= 5:
                print(q, "\n  minidb", str(got if m["ok"] else m["error"]["message"])[:400], "\n  sqlite", str(new)[:400])
        if shown:
            print("\n".join(s for s in made if s.startswith("CREATE")))
    print("%d queries, %d differ (%d where the versions of SQLite part)" % (args.rounds * args.queries, bad, versions))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
