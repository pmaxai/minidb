#!/usr/bin/env python3
"""Queries over tables for which minidb has made indexes of its own (a join
that looked a column up often), which SQLite does not have: rows must still
come in the order asked for, and as SQLite's scans give them where nothing
is asked. Joins first, that leave such indexes behind; then one-table
queries with =, IN (list / subquery), ranges and ORs, ORDER BY … LIMIT, groups
and DISTINCT, joins and correlated subqueries, and a few changes.

    python3 tools/probe_own_index.py [--bin ./minidb] [--seed 1] [--rounds 30]
"""
import argparse
import random
import re
import sys

import two_sqlites

TYPES = {"a": "INT", "b": "TEXT", "c": "REAL", "d": "", "e": "TEXT COLLATE NOCASE"}


def value(r, c, few):
    n = r.randrange(few)
    if r.random() < 0.04:
        return "NULL"
    if c == "a":
        return str(n)
    if c == "c":
        return "%d.5" % n if n % 3 else str(n)
    if c == "d":
        return r.choice([str(n), "'x%d'" % n])
    return "'%s%d'" % (r.choice("kK"), n) if c == "e" else "'k%d'" % n


def term(r, few, p=""):
    c = r.choice("aabbcde")
    k = r.random()
    if k < 0.2:
        return "%s%s = %s" % (p, c, value(r, c, few))
    if k < 0.5:
        return "%s%s IN (%s)" % (p, c, ", ".join(value(r, c, few) for _ in range(r.choice([1, 2, 4, 9]))))
    if k < 0.65:
        return "%s%s IN (SELECT %s FROM u WHERE u.id < %d)" % (p, c, c, r.choice([3, 8, 40]))
    if k < 0.8:
        return "%s%s %s %s" % (p, c, r.choice(["<", ">", "<=", ">="]), value(r, c, few))
    if k < 0.88:
        return "%s%s BETWEEN %s AND %s" % (p, c, value(r, c, few), value(r, c, few))
    if k < 0.94:
        return "(%s OR %s)" % (term(r, few, p), term(r, few, p))
    return "%sid < %d" % (p, r.randrange(3000))


def query(r, few):
    w = " AND ".join(term(r, few) for _ in range(r.choice([1, 1, 2])))
    k = r.random()
    by = r.choice("aabbcde")
    way = r.choice(["", "", " DESC"])
    lim = " LIMIT %d%s" % (r.choice([1, 3, 10, 50]), r.choice(["", "", " OFFSET 2"])) if r.random() < 0.7 else ""
    if k < 0.35:
        return "SELECT id, %s FROM t WHERE %s ORDER BY %s%s, id%s%s" % (by, w, by, way, r.choice(["", way]), lim)
    if k < 0.5:
        return "SELECT id, %s FROM t WHERE %s ORDER BY %s%s%s" % (by, w, by, way, lim)
    if k < 0.62:
        return "SELECT id, %s FROM t WHERE %s%s" % (by, w, lim)
    if k < 0.7:
        return "SELECT %s, count(*), min(id) FROM t WHERE %s GROUP BY %s%s" % (by, w, by, lim)
    if k < 0.73:
        return "SELECT DISTINCT %s FROM t WHERE %s ORDER BY 1%s%s" % (by, w, way, lim)
    if k < 0.79:
        what = r.choice(["max(id)", "min(id)", "max(id), min(id)", "max(%s), id" % by, "min(%s), id" % by, "max(%s)" % by, "count(*), max(%s)" % by])
        if " OR " in w:  # (sqlite3 may read the rows index by index: another of the equal ones comes first)
            what = what.replace("(%s), id" % by, "(%s)" % by).replace("max(e)", "lower(max(e))").replace("min(e)", "lower(min(e))")
        return "SELECT %s FROM t WHERE %s" % (what, w)
    if k < 0.88:
        c = r.choice("abcde")
        w = term(r, few, "t.")
        free = "" if " OR " in w else r.choice(["", "x"])  # (joins by ORs: probe_join_or.py)
        return "SELECT u.id, t.id FROM u JOIN t ON t.%s = u.%s WHERE %s AND u.id < %d%s" % (c, c, w, r.choice([5, 30]), "" if free else " ORDER BY t.%s, t.id, u.id%s" % (by, lim))
    c = r.choice("abcde")
    return "SELECT u.id, (SELECT t.id FROM t WHERE t.%s = u.%s AND %s ORDER BY t.%s%s, t.id LIMIT 1) FROM u" % (c, c, term(r, few, "t."), by, way)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--show", type=int, default=2)
    a = ap.parse_args()
    bad = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        few, rows = r.choice([5, 40, 200]), a.rows or r.choice([300, 1000, 3000])
        cols = ", ".join("%s %s" % x for x in TYPES.items())
        stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, %s)" % cols, "CREATE TABLE u (id INTEGER PRIMARY KEY, %s)" % cols]
        for name, n in (("t", rows), ("u", 60)):
            stmts.append("INSERT INTO %s VALUES %s" % (name, ", ".join("(%d, %s)" % (j + 1, ", ".join(value(r, c, few) for c in "abcde")) for j in range(n))))
        if r.random() < 0.3:
            stmts.append("CREATE INDEX ix ON t (%s)" % r.choice(["a", "b, a", "e", "c, id", "d"]))
        for c in "abcde":  # (an index of its own each)
            if r.random() < 0.7:
                stmts += ["SELECT count(*) FROM t x JOIN t y ON y.%s = x.%s WHERE x.id < 60" % (c, c)] * 2
        for _ in range(a.queries):
            q = query(r, few)
            if any(s.startswith("CREATE INDEX") for s in stmts):  # (it may read that one: another of the equal rows)
                q = re.sub(r"(SELECT (max|min)\(\w\)), id FROM", r"\1 FROM", q)
            stmts.append(q)
            if r.random() < 0.05:
                stmts.append(r.choice(["UPDATE t SET a = a + 1 WHERE id = %d" % r.randrange(300), "DELETE FROM t WHERE id = %d" % r.randrange(300),
                                       "INSERT INTO t (a, b, e) VALUES (%s, %s, %s)" % (value(r, "a", few), value(r, "b", few), value(r, "e", few))]))
        print("round %d: " % i, end="", flush=True)
        bad += two_sqlites.compare(a.bin, stmts, lambda s, new: False, a.show, True)
    print("%d differ" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
