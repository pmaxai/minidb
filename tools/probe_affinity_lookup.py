#!/usr/bin/env python3
"""Equality between columns of every pair of declared types (INT, TEXT, REAL,
NUMERIC, none; values of every kind) through the ways minidb finds rows:
column indexes, hash sets, joins, IN, EXISTS and scalar subqueries, also
after changes, against sqlite3. Exit 1 on a difference.

usage: tools/probe_affinity_lookup.py [SEED] [BIN] [ROUNDS]"""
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
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    binary = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "minidb")
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 100
    bad = total = 0
    for sd in range(seed, seed + rounds):
        r = random.Random(sd)
        stmts = ["CREATE TABLE a (id INTEGER PRIMARY KEY, k %s, n INT)" % r.choice(TYPES),
                 "CREATE TABLE b (id INTEGER PRIMARY KEY, k %s, m INT)" % r.choice(TYPES)]
        if r.random() < 0.8:
            stmts.append("CREATE INDEX bk ON b (%s)" % r.choice(["k", "k", "k, m"]))
        for t, n in (("a (k, n)", r.choice([5, 40])), ("b (k, m)", r.choice([30, 400, 3000]))):
            stmts.append("INSERT INTO %s VALUES %s" % (t, ", ".join("(%s, %d)" % (value(r), r.randint(0, 9)) for _ in range(n))))
        stmts += [statement(r) for _ in range(15)]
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
                if bad < 4:
                    print("DIFF seed %d (%s | %s)\n  %s\n  sqlite %s\n  minidb %s" % (sd, stmts[0], stmts[1], s, str(want)[:200], line[:200]))
    print(total, "statements", bad, "differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
