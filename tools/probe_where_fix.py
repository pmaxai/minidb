#!/usr/bin/env python3
"""Conditions with fixed parts, as applications send them with parameters in
place ((5 IS NULL OR a = 5), a = coalesce(NULL, a), CASE WHEN 1 THEN …,
subqueries that read no row of the query, WHERE 1 = 0, LIMIT 0), in queries,
joins, subqueries, views, WITH tables, UPDATE and DELETE: answers and errors
as SQLite's (src/wherefix.c, src/norows.c).

    python3 tools/probe_where_fix.py [--bin ./minidb] [--seed 1] [--rounds 20] [--order]
"""
import argparse
import random
import sys

import two_sqlites

COLS = {"id": "INTEGER PRIMARY KEY", "a": "INT", "b": "TEXT", "c": "REAL", "d": "", "e": "TEXT COLLATE NOCASE"}


def value(r):
    return r.choice(["NULL", "NULL", str(r.randrange(8)), "%d.5" % r.randrange(5), "'k%d'" % r.randrange(5), "'K%d'" % r.randrange(5), "'%d'" % r.randrange(8), "0", "1", "''"])


def asked(r):
    """a value, or a subquery that gives one for the whole statement: typed as its column is"""
    if r.random() < 0.75: return value(r)
    c = r.choice(["a", "b", "c", "d", "e", "id"])
    x = "(SELECT %s FROM u%s)" % (r.choice([c, c, c, "+" + c, "max(%s)" % c, "count(%s)" % c, "CAST(%s AS %s)" % (c, r.choice(["TEXT", "INT"])), "upper(%s)" % c, "%s COLLATE NOCASE" % c, "%s || ''" % c, value(r)]), r.choice(["", " WHERE id = %d" % r.randrange(14), " WHERE id = %d" % r.randrange(14)]))
    return x if r.random() < 0.8 else r.choice(["%s + 1", "2 * %s", "%s || ''", "coalesce(%s, 3)", "+%s", "%s COLLATE NOCASE", "(%s)"]) % x


def fixed(r, deep=0):
    """a condition that reads no row"""
    k = r.randrange(16)
    if k < 2: return r.choice(["0", "1", "NULL", "TRUE", "FALSE", "'x'", "'1'", "0.0", "2"])
    if k < 6: return "%s IS %sNULL" % (asked(r), r.choice(["", "NOT "]))
    if k < 8: return "%s %s %s" % (asked(r), r.choice(["=", "<>", "<", ">=", "IS", "IS NOT"]), asked(r))
    if k == 8: return "%s IN (%s, %s)" % (asked(r), asked(r), asked(r))
    if k == 9: return "%s BETWEEN %s AND %s" % (asked(r), asked(r), asked(r))
    if k == 10: return "%s LIKE 'k%%'" % asked(r)
    if k == 11: return "(SELECT %s FROM f%s)" % (r.choice(["v", "count(*)", "max(v) = 2", "k = 'on'"]), r.choice(["", " WHERE v = 1", " WHERE v > 5", " ORDER BY k LIMIT 1"]))
    if k == 12: return "%sEXISTS (SELECT 1 FROM f WHERE v %s %s)" % (r.choice(["", "NOT "]), r.choice(["=", ">"]), asked(r))
    if k == 13: return "%s IN (SELECT v FROM f%s)" % (asked(r), r.choice(["", " WHERE k = 'on'"]))
    if deep > 1: return "1"
    return "(%s %s %s)" % (fixed(r, deep + 1), r.choice(["AND", "OR"]), fixed(r, deep + 1))


def own(r, p):
    """a condition on p's row"""
    c = r.choice(["a", "a", "b", "c", "d", "e", "id"])
    k = r.randrange(12)
    if k < 6: return "%s%s %s %s" % (p, c, r.choice(["=", "=", "<>", "<", ">=", "IS", "IS NOT"]), asked(r))
    if k == 6: return "%s%s IN (%s, %s)" % (p, c, asked(r), asked(r))
    if k == 7: return "%s%s %s coalesce(%s, %s%s)" % (p, c, r.choice(["=", "=", "<", "<>", "IS"]), asked(r), p, r.choice([c, c, "a"]))
    if k == 8: return "ifnull(%s, %s%s) = %s%s" % (asked(r), p, c, p, c)
    if k == 9: return "%s%s IS %sNULL" % (p, c, r.choice(["", "NOT "]))
    if k == 10: return "%s%s BETWEEN %s AND %s" % (p, c, asked(r), asked(r))
    return "EXISTS (SELECT 1 FROM f WHERE f.v = %s%s)" % (p, c)


def cond(r, p="", deep=0):
    k = r.randrange(20)
    if deep > 2 or k < 5: return own(r, p)
    if k < 11:
        v, c = asked(r), r.choice(["a", "b", "c", "d", "e"])
        return "(%s IS NULL OR %s%s = %s)" % (v, p, c, v)
    x, y = cond(r, p, deep + 1), (fixed(r) if r.random() < 0.6 else cond(r, p, deep + 1))
    if r.random() < 0.5: x, y = y, x
    if k < 14: return "(%s %s %s)" % (x, r.choice(["AND", "OR", "OR"]), y)
    if k < 16: return "NOT (%s %s %s)" % (x, r.choice(["AND", "OR"]), y)
    if k == 16: return "CASE WHEN %s THEN %s%s END" % (fixed(r), x, r.choice([" ELSE %s" % y, " WHEN %s THEN %s" % (fixed(r), y), " WHEN %s THEN 1 ELSE %s" % (cond(r, p, 3), y), ""]))
    if k == 17: return "iif(%s, %s, %s)" % (fixed(r), x, y)
    if k == 18: return "%s(%s)" % (r.choice(["likely", "unlikely"]), x)
    return "NOT %s" % own(r, p)


def where(r, p=""):
    w = [cond(r, p) for _ in range(r.choice([1, 1, 2, 3]))]
    if r.random() < 0.15: w.append(fixed(r))
    if r.random() < 0.02: w.append(r.choice(["nosuch = 1", "(1 OR nosuch)", "(1 = 1 OR EXISTS (SELECT nosuch FROM f))", "(1 = 0 AND EXISTS (SELECT nosuch FROM f))", "count(*) = 1"]))
    r.shuffle(w)
    return " AND ".join(w)


FROMS = ["(SELECT a, count(*) AS b, max(c) AS c, min(d) AS d, max(e) AS e, min(id) AS id FROM t GROUP BY a)", "(SELECT DISTINCT a, b, c, d, e, id FROM t)", "vv",
         "(SELECT * FROM t WHERE a < 4 UNION ALL SELECT * FROM u)", "(SELECT *, row_number() OVER (ORDER BY id) AS rn FROM t)", "(SELECT * FROM t ORDER BY b, id LIMIT 20)", "w"]


def unordered(r):
    """… whose rows come as SQLite goes through a small table"""
    lim = r.choice(["", "", " LIMIT 5"])
    if r.random() < 0.7: return "SELECT %s FROM t WHERE %s%s" % (r.choice(["id", "id", "a", "id, b", "*"]), where(r), lim)
    if r.random() < 0.5: return "SELECT a, count(*) FROM t WHERE %s GROUP BY a%s" % (where(r), lim)
    return "SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE %s%s" % (where(r, r.choice(["t.", "u."])), lim)


def statement(r):
    k = r.random()
    lim = r.choice(["", "", "", " LIMIT 5", " LIMIT 0"])
    if k < 0.3: return "SELECT id FROM t WHERE %s ORDER BY %sid%s" % (where(r), r.choice(["", "a, ", "b DESC, "]), lim)
    if k < 0.4: return "SELECT count(*), sum(id), max(b) FROM t WHERE %s%s" % (where(r), lim)
    if k < 0.45: return "SELECT a, count(*), sum(id) FROM t WHERE %s GROUP BY a ORDER BY a%s" % (where(r), lim)
    if k < 0.58:
        return "SELECT t.id, u.id FROM t %s u ON %s%s%s ORDER BY t.id, u.id%s" % (r.choice(["JOIN", "LEFT JOIN"]), r.choice(["u.a = t.a AND ", "", "u.id = t.a AND "]), where(r, "u."), r.choice(["", " WHERE " + where(r, "t.")]), lim)
    if k < 0.75:
        q = r.choice(FROMS)
        s = "SELECT %s FROM %s x WHERE %s" % (r.choice(["count(*), min(x.id)", "x.id, x.a"]), q, where(r, "x."))
        if "x.id, x.a" in s: s += " ORDER BY x.id, x.a" + lim
        return "WITH w AS (SELECT a, max(b) AS b, c, d, e, id FROM t GROUP BY id) " * (q == "w") + s
    if k < 0.88:
        return "SELECT u.id, (SELECT %s FROM t WHERE t.a = u.a AND %s%s) FROM u ORDER BY u.id" % (r.choice(["count(*)", "sum(t.id)", "max(t.b)"]), r.choice([where(r, "t."), "(u.b IS NULL OR %s)" % cond(r, "t."), "(%s OR u.c > t.c)" % fixed(r)]), r.choice(["", "", " LIMIT 0"]))
    if k < 0.92: return "UPDATE t SET c = c + 1 WHERE %s" % where(r)
    if k < 0.94: return "DELETE FROM t WHERE %s AND id > 100" % where(r)
    if k < 0.97: return "SELECT id FROM u WHERE id IN (SELECT a FROM t WHERE %s%s) ORDER BY id" % (where(r, "t."), r.choice(["", " ORDER BY t.id LIMIT 0"]))
    return "SELECT * FROM t WHERE %s UNION SELECT * FROM u WHERE %s ORDER BY 1, 2, 3, 4, 5, 6%s" % (where(r), where(r), lim)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=150)
    ap.add_argument("--show", type=int, default=4)
    ap.add_argument("--order", action="store_true", help="statements without ORDER BY: the rows as SQLite has them (but for one in 1,000: conditions made of constants that its planner does not see through)")
    a = ap.parse_args()
    bad, other = 0, []
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        cols = ", ".join("%s %s" % x for x in COLS.items())
        stmts = ["CREATE TABLE t (%s)" % cols, "CREATE TABLE u (%s)" % cols, "CREATE TABLE f (k TEXT, v INT)", "INSERT INTO f VALUES ('on', 1), ('off', 0), ('n', NULL), ('x', 2)"]
        for name, n in (("t", r.choice([5, 120, 700])), ("u", 12)):
            stmts.append("INSERT INTO %s VALUES %s" % (name, ", ".join("(%d, %s)" % (j + 1, ", ".join(value(r) for _ in "abcde")) for j in range(n))))
        stmts.append("CREATE VIEW vv AS SELECT a, max(b) AS b, c, d, e, id FROM t GROUP BY id")
        if r.random() < 0.6: stmts.append("CREATE INDEX ix ON t (%s)" % r.choice(["a", "b", "e", "a, b", "d"]))
        for _ in range(a.queries):
            s = (unordered if a.order else statement)(r)
            stmts.append(s)
            if s.startswith(("UPDATE", "DELETE")): stmts += ["SELECT changes()", "SELECT * FROM t ORDER BY id"]
        print("round %d: " % i, end="", flush=True)
        bad += two_sqlites.compare(a.bin, stmts, None, a.show, order=other if a.order else None)
    if a.order:
        for s, want, got in other[:a.show]: print("%s\n   sqlite3 %s\n   minidb  %s" % (s[:600], want, got))
        if len(other) * 1000 > a.rounds * a.queries: bad += len(other)
        print("%d statements with their rows in another order" % len(other))
    print("%d differ" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
