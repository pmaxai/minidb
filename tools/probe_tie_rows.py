#!/usr/bin/env python3
"""Which of equal rows come, and in which order: one-table queries whose
conditions, ORDER BY and LIMIT leave many ties, over tables with indexes on
some of the columns, where the way SQLite reads the table decides (its costs
for a small LIMIT, too). Rows, groups, DISTINCT, windows, and all of these per
row of another table. Where both SQLites agree (two_sqlites.py). SQLite also
chooses among plans that cost the same by rules that joincost.c does not know:
exit 1 above one statement in 300.

    python3 tools/probe_tie_rows.py [--bin ./minidb] [--seed 1] [--rounds 60] [--queries 40]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

import two_sqlites

COLS = "abcdef"
DECLS = {"a": "INT", "b": "TEXT", "c": "INT", "d": "REAL", "e": "TEXT COLLATE NOCASE", "f": ""}


def value(r, c):
    if c == "a": return str(r.randrange(8))
    if c == "b": return "'k%d'" % r.randrange(6)
    if c == "c": return str(r.randrange(12))
    if c == "d": return r.choice(["1.5", "2.5", "3.0", "4.5"])
    if c == "e": return r.choice(["'x'", "'X'", "'y'", "'Yy'", "'yy'", "'z'"])
    return r.choice(["1", "2", "2.0", "'1'", "'q'", "NULL"])


def term(r, p=""):
    c, k = r.choice(COLS), r.random()
    x = p + c
    if k < 0.40: return "%s = %s" % (x, value(r, c))
    if k < 0.57: return "%s %s %s" % (x, r.choice(["<", ">", "<=", ">="]), value(r, c))
    if k < 0.67: return "%s IN (%s)" % (x, ", ".join(value(r, c) for _ in range(r.choice([1, 2, 3]))))
    if k < 0.75: return "%s IS %sNULL" % (x, r.choice(["", "NOT "]))
    if k < 0.80: return "%s <> %s" % (x, value(r, c))
    if k < 0.84: return "%sb LIKE 'k%%'" % p
    if k < 0.90: return "%sid %s %d" % (p, r.choice("<>"), r.randrange(300))
    if k < 0.95: return "(%s = %s OR %s = %s)" % (x, value(r, c), p + r.choice("ac"), value(r, "a"))
    return "%s BETWEEN %s AND %s" % (x, *sorted([value(r, c), value(r, c)]))


def where(r, more=(), p=""):
    terms = list(more) + [term(r, p) for _ in range(r.choice([0, 1, 1, 1, 2, 2, 3]))]
    r.shuffle(terms)
    return " WHERE " + " AND ".join(terms) if terms else ""


def order(r, p=""):
    k = r.random()
    if k < 0.08: return " ORDER BY %s%s * 2%s" % (p, r.choice("ac"), r.choice(["", " DESC"]))
    return " ORDER BY " + ", ".join(p + c + r.choice(["", " DESC", " DESC", "", " NULLS LAST" if r.random() < 0.1 else ""]) for c in r.sample(COLS, r.choice([1, 1, 1, 2])))


def limit(r):
    return r.choice(["", "", " LIMIT 1", " LIMIT 1", " LIMIT 2", " LIMIT 3", " LIMIT 5", " LIMIT 10", " LIMIT 20 OFFSET 5"])


def query(r):
    k, c, cols = r.random(), r.choice(COLS), r.choice(["id", "id, a", "*", "a, id", "id, a, b, c, d", "b, e"])
    if k < 0.45: return "SELECT %s FROM t%s%s%s" % (cols, where(r), order(r), limit(r))
    if k < 0.52: return "SELECT %s FROM t%s%s" % (cols, where(r), limit(r))
    if k < 0.60: return "SELECT %s, count(*) FROM t%s GROUP BY %s%s%s" % (c, where(r), c, r.choice(["", " ORDER BY 2", " ORDER BY 2 DESC", " ORDER BY 1 DESC"]), limit(r))
    if k < 0.64: return "SELECT %s, max(%s), id FROM t%s GROUP BY %s" % (c, r.choice(COLS), where(r), c)
    if k < 0.70: return "SELECT DISTINCT %s FROM t%s%s%s" % (r.choice([c, "a, b", "e", "c, d"]), where(r), r.choice(["", " ORDER BY 1", " ORDER BY 1 DESC"]), limit(r))
    if k < 0.75: return "SELECT id, row_number() OVER (%s) AS n FROM t%s ORDER BY n%s" % (r.choice(["", "PARTITION BY %s" % r.choice(COLS)]) + order(r), where(r), limit(r))
    if k < 0.80: return "SELECT group_concat(id) FROM (SELECT id FROM t%s%s%s)" % (where(r), order(r), limit(r))
    sub = where(r, ["t.%s = u.%s" % (c, c)] if r.random() < 0.8 else ["t.%s %s u.%s" % (c, r.choice(["<", ">="]), c)], "t.")
    if k < 0.94: return "SELECT u.id, (SELECT t.id FROM t%s%s LIMIT 1) FROM u" % (sub, order(r, "t."))
    return "SELECT u.id, (SELECT group_concat(id) FROM (SELECT t.id FROM t%s%s%s)) FROM u" % (sub, order(r, "t."), limit(r))


def tables(r, rows, expressions=False):
    n = rows or r.choice([20, 200, 900, 3000])
    key = r.choice(["id INTEGER PRIMARY KEY", "id INTEGER PRIMARY KEY", "id INT PRIMARY KEY", "id INT"])
    rowless = key == "id INT PRIMARY KEY" and r.random() < 0.4
    row = lambda i: "(%d, %s)" % (i + 1, ", ".join("NULL" if r.random() < 0.05 else value(r, c) for c in COLS))
    out = ["CREATE TABLE t (%s, %s)%s" % (key, ", ".join("%s %s" % x for x in DECLS.items()), " WITHOUT ROWID" if rowless else ""),
           "CREATE TABLE u (id INTEGER PRIMARY KEY, %s)" % ", ".join("%s %s" % x for x in DECLS.items())]
    out += ["INSERT INTO %s VALUES %s" % (t, ", ".join(row(i) for i in range(m))) for t, m in (("t", n), ("u", 12))]
    for i in range(r.choice([1, 1, 2, 3])):
        k = r.random()
        items = ", ".join(c + (" DESC" if r.random() < 0.08 else "") for c in r.sample(COLS, r.choice([1, 1, 2, 3])))
        out.append("CREATE INDEX i%d ON t (%s)%s" % (i, "a * 2" if k < 0.2 and expressions else items, " WHERE %s" % r.choice(["a > 2", "b IS NOT NULL", "c = 3"]) if k > 0.93 else ""))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--queries", type=int, default=40)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--expressions", action="store_true", help="indexes on expressions, too (joincost.c does not know what they cost)")
    ap.add_argument("--show", type=int, default=2)
    a = ap.parse_args()
    total = wrong = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        stmts = tables(r, a.rows, a.expressions)
        head = len(stmts)
        stmts += [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(stmts) + ";\n", text=True, capture_output=True).stdout.splitlines()
        if len(out) != len(stmts): sys.exit("round %d: %d answers to %d statements" % (i, len(out), len(stmts)))
        for s, line, (new, old) in list(zip(stmts, out, two_sqlites.both(stmts)))[head:]:
            if isinstance(new, str) or json.dumps(new) != json.dumps(old): continue
            got = json.loads(line).get("rows")
            total += 1
            if json.dumps(got) == json.dumps(new): continue
            wrong += 1
            if wrong > a.show: continue
            db = sqlite3.connect(":memory:")
            for x in stmts[:head]: db.execute(x)
            first = [x for x in zip(new, got or []) if x[0] != x[1]][:1]
            print("round %d: %s\n   sqlite3 %s\n   minidb  %s\n   with %s\n   %s" % (i, s, str(first[0][0] if first else new)[:300], str(first[0][1] if first else got)[:300],
                  "; ".join(stmts[:1] + stmts[4:head]), "; ".join(x[3] for x in db.execute("EXPLAIN QUERY PLAN " + s))))
    problems = wrong if wrong * 300 > total else 0
    print("%d statements, %d with other rows, %d problems" % (total, wrong, problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
