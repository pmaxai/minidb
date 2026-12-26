#!/usr/bin/env python3
"""Random SELECTs over a small table of odd values (mixed types in every
column, NULLs, blobs, zero bytes, numbers at the ends of their range, equal
values of different types), with and without indexes: WHERE, GROUP BY,
HAVING, aggregates with DISTINCT, ORDER BY and FILTER, windows with frames,
DISTINCT, compounds, ORDER BY with collations and NULLS, joins of the table
with itself. Compared with what two versions of SQLite agree on
(tools/two_sqlites.py).
usage: python3 tools/probe_mixed.py [--bin BIN] [--seed N] [--rounds N] [--n N] [--rows N]"""
import argparse, os, random, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import two_sqlites

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--rounds", type=int, default=10)
ap.add_argument("--n", type=int, default=600, help="queries a round")
ap.add_argument("--rows", type=int, help="rows of the table (default: 5 to 40); joins are only counted then")
ap.add_argument("--show", type=int, default=8)
opt = ap.parse_args()

VALUES = ["NULL", "NULL", "0", "1", "1", "2", "-1", "1.0", "1.5", "0.0", "-0.0", "'1'", "'1.0'", "'01'", "'a'", "'A'", "'a '", "'b'", "'B'", "''", "' '", "'abc'", "'ä'", "'Ä'",
          "x''", "x'31'", "x'61'", "x'6162'", "9223372036854775807", "-9223372036854775808", "9223372036854775807.0", "9007199254740993", "9007199254740992.0", "1e100", "-1e100", "0.1", "'0.1'", "'1e2'", "100", "'100'", "3", "4", "5", "'z'"]
BIG = ["-0.0", "9007199254740992.0", "9223372036854775807.0", "9007199254740993", "9223372036854775807", "-9223372036854775808", "1e100", "-1e100"]  # (versions write some of these differently, and sums of them depend on the order)
COLS = ["a", "b", "c", "d", "e", "f"]
TYPES = {"a": "INTEGER", "b": "TEXT", "c": "REAL", "d": "", "e": "NUMERIC", "f": "TEXT COLLATE NOCASE"}


def table(r, n):
    out = ["CREATE TABLE t(id INTEGER PRIMARY KEY, %s)" % ", ".join(("%s %s" % (c, TYPES[c])).strip() for c in COLS)]
    use = VALUES if r.random() < 0.2 else [v for v in VALUES if v not in BIG]
    pool = [r.choice(use) for _ in range(r.choice([3, 6, 40]))]
    out += ["INSERT INTO t(%s) VALUES %s" % (", ".join(COLS), ", ".join("(%s)" % ", ".join(r.choice(pool) for _ in COLS) for _ in range(n)))]
    for i in range(r.choice([0, 0, 1, 3])):
        cols = r.sample(COLS, r.randint(1, 2))
        out.append("CREATE INDEX i%d ON t(%s)" % (i, ", ".join(c + r.choice(["", "", " DESC", " COLLATE NOCASE"]) for c in cols)))
    return out


def term(r, p=""):
    k = r.random()
    c = p + r.choice(COLS)
    if k < 0.6: return c
    if k < 0.7: return "%s + %s" % (c, r.choice(["0", "1", p + "a"]))
    if k < 0.75: return "typeof(%s)" % c
    if k < 0.8: return "%s || ''" % c
    if k < 0.85: return "+" + c
    if k < 0.9: return "CAST(%s AS %s)" % (c, r.choice(["INTEGER", "TEXT", "REAL", "NUMERIC", "BLOB"]))
    if k < 0.95: return "%s COLLATE %s" % (c, r.choice(["NOCASE", "BINARY", "RTRIM"]))
    return p + "id % 3"


def cond(r, p="", d=0):
    k = r.random()
    if d < 2 and k < 0.2: return "(%s %s %s)" % (cond(r, p, d + 1), r.choice(["AND", "OR"]), cond(r, p, d + 1))
    if k < 0.25: return "NOT (%s)" % cond(r, p, d + 1) if d < 2 else p + "a IS NULL"
    x = term(r, p)
    if k < 0.6: return "%s %s %s" % (x, r.choice(["=", "<", "<=", ">", ">=", "<>", "IS", "IS NOT"]), r.choice([r.choice(VALUES), term(r, p)]))
    if k < 0.7: return "%s %sIN (%s)" % (x, r.choice(["", "NOT "]), ", ".join(r.choice(VALUES) for _ in range(r.randint(1, 4))))
    if k < 0.78: return "%s %sBETWEEN %s AND %s" % (x, r.choice(["", "NOT "]), r.choice(VALUES), r.choice(VALUES))
    if k < 0.84: return "%s IS %sNULL" % (x, r.choice(["", "NOT "]))
    if k < 0.9: return "%s IN (SELECT %s FROM t%s)" % (x, r.choice(COLS), r.choice(["", " WHERE id < 5", " WHERE a > 0"]))
    if k < 0.95: return x
    return "%s = (SELECT %s(%s) FROM t)" % (x, r.choice(["min", "max"]), r.choice(COLS))


def order(r, p="", more=True):
    ts = ["%s%s%s" % (term(r, p), r.choice(["", "", " DESC", " ASC"]), r.choice(["", "", "", " NULLS FIRST", " NULLS LAST"])) for _ in range(r.randint(1, 2))]
    if more: ts.append(p + "id")
    return "ORDER BY " + ", ".join(ts)


def aggregate(r, over=False):
    f = r.choice(["count", "sum", "total", "avg", "min", "max", "group_concat", "count(*)"])
    if f == "count(*)": s = f
    else:
        distinct = not over and r.random() < 0.25
        x = term(r)
        s = "%s(%s%s%s" % (f, "DISTINCT " if distinct else "", x, "" if f != "group_concat" or distinct or r.random() < 0.5 else ", " + r.choice(["'-'", "''", "NULL", "b", "1", "x'2c'"]))
        if f == "group_concat" and distinct: s = "count(DISTINCT %s" % x
        elif f == "group_concat" and not over: s += " " + order(r)
        s += ")"
    if r.random() < 0.2: s += " FILTER (WHERE %s)" % cond(r, "", 1)
    return s


def frame(r):
    k = r.random()
    if k < 0.5: return ""
    a = ["UNBOUNDED PRECEDING", "%d PRECEDING" % r.randint(0, 3), "CURRENT ROW", "%d FOLLOWING" % r.randint(0, 3)]
    b = ["%d PRECEDING" % r.randint(0, 3), "CURRENT ROW", "%d FOLLOWING" % r.randint(0, 3), "UNBOUNDED FOLLOWING"]
    kind = r.choice(["ROWS", "ROWS", "GROUPS", "RANGE"])
    if kind == "RANGE": a, b = ["UNBOUNDED PRECEDING", "CURRENT ROW"], ["CURRENT ROW", "UNBOUNDED FOLLOWING"]
    return " %s BETWEEN %s AND %s%s" % (kind, r.choice(a), r.choice(b), r.choice(["", "", "", " EXCLUDE CURRENT ROW", " EXCLUDE TIES", " EXCLUDE GROUP"]))


def window(r):
    k = r.random()
    part = "PARTITION BY %s " % term(r) if r.random() < 0.5 else ""
    if k < 0.3: return "%s OVER (%s%s)" % (r.choice(["row_number()", "ntile(3)"]), part, order(r))
    if k < 0.5: return "%s OVER (%s%s)" % (r.choice(["rank()", "dense_rank()", "cume_dist()", "percent_rank()"]), part, order(r, "", False))
    if k < 0.7: return "%s OVER (%s%s%s)" % (r.choice(["lag(%s)", "lead(%s, 2, 'x')", "first_value(%s)", "last_value(%s)", "nth_value(%s, 2)"]) % term(r), part, order(r), frame(r))
    return "%s OVER (%s%s%s)" % (aggregate(r, True), part, order(r), frame(r))


def query(r):
    k = r.random()
    where = " WHERE " + cond(r) if r.random() < 0.6 else ""
    if k < 0.25:
        return "SELECT id, %s FROM t%s %s%s" % (term(r), where, order(r), r.choice(["", "", " LIMIT 5", " LIMIT 3 OFFSET 2"]))
    if k < 0.45:
        g = [term(r) for _ in range(r.randint(1, 2))]
        having = " HAVING %s %s %s" % (aggregate(r), r.choice([">", "=", "<", "IS NOT"]), r.choice(VALUES)) if r.random() < 0.3 else ""
        return "SELECT min(id), %s, %s FROM t%s GROUP BY %s%s ORDER BY min(id)" % (aggregate(r), aggregate(r), where, ", ".join(g), having)
    if k < 0.55: return "SELECT %s, %s FROM t%s" % (aggregate(r), aggregate(r), where)
    if k < 0.72: return "SELECT id, %s FROM t%s ORDER BY id" % (window(r), where)
    if k < 0.8: return "SELECT count(*) FROM (SELECT DISTINCT %s, %s FROM t%s)" % (term(r), term(r), where)
    if k < 0.9:
        op = r.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
        return "SELECT count(*), sum(typeof(x) = 'text') FROM (SELECT %s AS x FROM t%s %s SELECT %s FROM t%s)" % (r.choice(COLS), where, op, r.choice(COLS), " WHERE " + cond(r) if r.random() < 0.5 else "")
    on = "x.%s %s y.%s" % (r.choice(COLS), r.choice(["=", "=", "=", "<", "IS"]), r.choice(COLS))
    if opt.rows: return "SELECT count(*), sum(x.id), sum(y.id) FROM t x %sJOIN t y ON %s AND %s" % (r.choice(["", "LEFT "]), on, cond(r, r.choice(["x.", "y."])))
    return "SELECT x.id, y.id FROM t x %sJOIN t y ON %s%s ORDER BY x.id, y.id" % (r.choice(["", "LEFT "]), on, " AND " + cond(r, "y.") if r.random() < 0.4 else "")


def known(s, new):
    if "-0.0" in stmts[1] and re.search("count|DISTINCT|GROUP", s): return True  # (0 in an INTEGER column to 3.45, -0.0 to 3.55)
    if big and "IN (SELECT c" in s: return True  # (IN makes an integer beyond 2^53 a REAL where the column is one)
    return "OVER" in s and "FOLLOWING" in s and re.search("sum|avg|total", s) and big  # (in and out of a sum in another order)


bad = 0
for i in range(opt.rounds):
    r = random.Random(opt.seed * 1000 + i)
    stmts = table(r, opt.rows or r.choice([5, 12, 12, 40]))
    big = any(v in stmts[1] for v in BIG)
    stmts += [query(r) for _ in range(opt.n)]
    print("round %d: " % i, end="", flush=True)
    n = two_sqlites.compare(opt.bin, stmts, known, opt.show, True)
    if n: open("/tmp/probe_mixed.sql", "w").write("".join(s + ";\n" for s in stmts))
    bad += n
print("%d differ" % bad)
sys.exit(bad > 0)
