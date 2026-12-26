#!/usr/bin/env python3
"""Equality between columns of every pair of declared types (INT, TEXT, REAL,
NUMERIC, none; values of every kind) through the ways minidb finds rows:
column indexes, hash sets, joins, IN, EXISTS and scalar subqueries, also
after changes, against sqlite3; and all comparisons, lists and BETWEEN of a
column, or an expression of one, with fixed values (another table's column,
a subquery, a CAST, a number, a text), twice each, as copies of the values
answer the second time. Exit 1 on a difference.

usage: tools/probe_affinity_lookup.py [--bin B] [--seed S] [--rounds N] [--all]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TYPES = ["INT", "TEXT", "REAL", "", "NUMERIC"]


def value(r):
    return r.choice(["NULL", str(r.randint(0, 60)), "'%d'" % r.randint(0, 60), "%d.0" % r.randint(0, 60), "'x%d'" % r.randint(0, 9),
                     "x'35'", "2.5", "5.000000000000001", str(2 ** 53 + r.randint(0, 2)), "%d.0" % 2 ** 53, "-0.0"])


def item(r, t):
    c = "%s.k" % t
    return r.choice([c, c, c, c, c, "+" + c, c + " || ''", "%s.j ->> '$.v'" % t, "json_extract(%s.j, '$.v')" % t, "CAST(%s AS TEXT)" % c, "CAST(%s AS INT)" % c, "abs(%s)" % c, "coalesce(%s, 7)" % c, "%s.m" % t])


def fixed(r):
    return r.choice(["a.k", "a.k", "a.k", "a.k", "a.id", "+a.k", "CAST(a.k AS TEXT)", "a.k || ''", value(r), value(r), "CAST(%s AS TEXT)" % value(r), "CAST(%s AS REAL)" % value(r), "(SELECT x.k FROM a x WHERE x.id = 3)",
                     "(SELECT x.id FROM a x WHERE x.id = 3)", "a.n"])


def compared(r):
    x = item(r, "b")
    k = r.random()
    if k < 0.1:
        return "%s %sBETWEEN %s AND %s" % (x, r.choice(["", "NOT "]), fixed(r), fixed(r))
    if k < 0.25:
        return "%s %sIN (%s)" % (x, r.choice(["", "NOT "]), ", ".join(fixed(r) for _ in range(r.choice([1, 2, 5]))))
    x = [x, fixed(r)]
    r.shuffle(x)
    return "%s %s %s" % (x[0], r.choice(["=", "=", "<", ">", "<=", ">=", "<>", "IS", "IS NOT"]), x[1])


def ranged(r):
    c = compared(r) + (" AND " + r.choice([compared(r), "b.m > 3", "b.id > 9"]) if r.random() < 0.4 else "")
    return r.choice(["SELECT a.id, (SELECT count(*) || ' ' || coalesce(min(b.id), '-') FROM b WHERE %s) FROM a WHERE a.id < 6",
                     "SELECT count(*), sum(b.id) FROM b, a WHERE a.id = 2 AND %s",
                     "SELECT a.id, count(b.id), sum(b.id) FROM a LEFT JOIN b ON %s WHERE a.id < 5 GROUP BY a.id",
                     "SELECT a.id, EXISTS (SELECT 1 FROM b WHERE %s) FROM a WHERE a.id < 6"]) % c


def statement(r):
    n = r.choice(["", "NOT "])
    f = r.choice(["b.k = a.k", "a.k = b.k", "b.k = a.id", "b.k = a.k AND b.m > 3", "b.id = a.k"])
    e = r.choice([f, f, "b.k = a.k COLLATE NOCASE"])
    return r.choice([
        "SELECT a.id, b.id FROM a, b WHERE %s ORDER BY 1, 2" % f,
        "SELECT a.id, b.id FROM a LEFT JOIN b ON %s ORDER BY 1, 2" % f,
        "SELECT b.id, a.id FROM b JOIN a ON %s ORDER BY 1, 2" % f,
        "SELECT id FROM a WHERE k %sIN (SELECT k FROM b) ORDER BY id" % n,
        "SELECT id FROM b WHERE k %sIN (SELECT k FROM a) ORDER BY id" % n,
        "SELECT id, (SELECT count(*) FROM b WHERE %s) FROM a ORDER BY id" % f,
        "SELECT id FROM b WHERE k = (SELECT k FROM a WHERE id = 2) ORDER BY id",
        "SELECT id FROM b WHERE k = %s ORDER BY id" % value(r),
        "SELECT count(*) FROM b WHERE k >= %s AND k < %s" % (value(r), value(r)),
        "SELECT id FROM a WHERE %sEXISTS (SELECT 1 FROM b WHERE %s) ORDER BY id" % (n, e),
        "SELECT id, EXISTS (SELECT * FROM b WHERE %s) FROM a ORDER BY id" % e,
        "WITH b(k, m, id) AS (VALUES (5, 1, 1), ('7', 9, 2), (8.0, 4, 3)) SELECT id FROM a WHERE %sEXISTS "
        "(SELECT 1 FROM b WHERE %s) ORDER BY id" % (n, e),
        "UPDATE a SET n = n + 1 WHERE EXISTS (SELECT 1 FROM b WHERE %s)" % e,
        "DELETE FROM b WHERE id < 50 AND EXISTS (SELECT 1 FROM b AS x WHERE x.k = b.k)",
        "DELETE FROM b WHERE id %% 50 = %d" % r.randint(0, 49),
        "INSERT INTO b (k, m) VALUES (%s, 1)" % value(r),
        "SELECT sum(n) FROM a"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--all", action="store_true", help="show all differences")
    a = ap.parse_args()
    seed, binary, rounds = a.seed, a.bin, a.rounds
    bad = total = 0
    for sd in range(seed, seed + rounds):
        r = random.Random(sd)
        stmts = ["CREATE TABLE a (id INTEGER PRIMARY KEY, k %s, n INT)" % r.choice(TYPES),
                 "CREATE TABLE b (id INTEGER PRIMARY KEY, k %s, m INT, j TEXT AS (json_object('v', CASE WHEN typeof(k) = 'blob' OR (typeof(k) = 'real' AND (k <> round(k, 3) OR k > 1e9)) THEN NULL ELSE k END)))" % r.choice(TYPES)]
        if r.random() < 0.8:
            stmts.append("CREATE INDEX bk ON b (%s)" % r.choice(["k", "k", "k, m"]))
        for t, n in (("a (k, n)", r.choice([5, 40])), ("b (k, m)", r.choice([30, 400, 3000] if sd % 2 else [400, 5000, 5000, 20000]))):
            stmts.append("INSERT INTO %s VALUES %s" % (t, ", ".join("(%s, %d)" % (value(r), r.randint(0, 9)) for _ in range(n))))
        stmts += [statement(r) for _ in range(15)] if sd % 2 else [q for _ in range(12) for q in [ranged(r)] * 2]
        if sd % 2 == 0:  # (3.55 keeps -0.0 in an INT column, and writes more digits of a real into JSON)
            stmts = [s.replace("-0.0", "0.0").replace("%d.0" % 2 ** 53, "77.5") for s in stmts]
        con = sqlite3.connect(":memory:", isolation_level=None)
        out = subprocess.run([binary, "--json"], input=";\n".join(stmts) + ";\n", stdout=subprocess.PIPE, text=True, check=False)
        lines = out.stdout.splitlines()
        if len(lines) != len(stmts):
            print("seed", sd, len(lines), "answers for", len(stmts), "statements")
            bad += 1
        for s, line in zip(stmts, lines):
            total += 1
            want, got = [list(x) for x in con.execute(s)], json.loads(line)
            if not got["ok"] or ("rows" in got and got["rows"] != want):
                bad += 1
                if bad < 4 or a.all:
                    print("DIFF seed %d (%s | %s)\n  %s\n  sqlite %s\n  minidb %s" % (sd, stmts[0], stmts[1], s, str(want)[:200], line[:200]))
    print(total, "statements", bad, "differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
