#!/usr/bin/env python3
"""Queries answered from the entries of an index in the file (cold_index.c):
how many rows, the first ones, the least and greatest, for equalities on the
first one to four columns of an index, bounds on the next one or on the
rowid. Every query has a process of its own on a table of more than 4096
rows, now and then after changes; every answer against sqlite3.

usage: tools/probe_cold_counts.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

KINDS = {"a": "INT", "b": "TEXT", "c": "REAL", "d": "", "e": "TEXT COLLATE NOCASE"}


def value(r, c):
    x = r.randrange({"a": 5, "b": 4, "c": 6, "d": 3, "e": 4}[c])
    if r.random() < 0.05:
        return "NULL"
    return {"a": str(x), "b": "'%s'" % ["x", "y", "longer than eight", "longer than nine"][x % 4], "c": "%d.5" % x if x % 2 else str(x), "d": r.choice([str(x), "%d.0" % x, "'%d'" % x]),
            "e": "'%s'" % r.choice(["Ab", "aB", "b", "C"])}[c]


def bound(r, col, v):
    k = r.random()
    if k < 0.6:
        return "%s %s %s" % (col, r.choice(["<", "<=", ">", ">="]), v())
    if k < 0.8:
        return "%s BETWEEN %s AND %s" % (col, v(), v())
    return "%s IS NOT NULL" % col


def query(r, indexes, n):
    ix = r.choice(indexes)
    cols = [c for c in ix if c != "id"]
    fixed = r.randint(0 if len(cols) > 1 else 1, len(cols))
    terms = ["%s %s %s" % (c, r.choice(["=", "=", "=", "IS"]), value(r, c)) for c in cols[:fixed]]
    more = r.random()
    if fixed < len(cols) and more < 0.5:
        c = cols[fixed]
        terms.append(bound(r, c, lambda: value(r, c)))
    elif more < 0.75:
        terms.append(bound(r, r.choice(["id", "rowid"]), lambda: str(r.randrange(-5, n + 5)) + r.choice(["", "", ".5"])))
    if r.random() < 0.15:
        c = r.choice("abcde")
        terms.append(r.choice(["%s = %s" % (c, value(r, c)), "%s IN (%s, %s)" % (c, value(r, c), value(r, c)), "length(b) > 2"]))
    r.shuffle(terms)
    w = " WHERE " + " AND ".join(terms) if terms else ""
    k = r.random()
    if k < 0.5:
        return "SELECT count(*) FROM t" + w
    if k < 0.6:
        c = r.choice(["id"] + [x for x in cols if x in "abc"] + list("abc"))  # (d, e: 1 or 1.0, a or A is the one read first)
        return "SELECT %s(%s) FROM t%s" % (r.choice(["min", "max"]), c, w)
    desc = r.choice(["", " DESC"])
    by = r.choice([["id"], cols[fixed:] + ["id"], cols + ["id"]])
    return "SELECT id, %s FROM t%s ORDER BY %s LIMIT %d%s" % (r.choice(["a", "b, d", cols[0]]), w, ", ".join(c + desc for c in by), r.choice([1, 3, 10, 100]), r.choice(["", "", " OFFSET 5"]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--queries", type=int, default=120)
    a = ap.parse_args()
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.choice([4200, 5000, 9000, 20000])
        lite = sqlite3.connect(":memory:", isolation_level=None)
        indexes = [r.sample("abcde", r.choice([1, 2, 3, 3, 4])) + (["id"] if r.random() < 0.1 else []) for _ in range(r.choice([1, 2, 3]))]
        setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, %s)" % ", ".join("%s %s" % x for x in KINDS.items())]
        for i in range(0, n, 1000):
            setup.append("INSERT INTO t VALUES " + ", ".join("(%d, %s)" % (j + 1, ", ".join(value(r, c) for c in KINDS)) for j in range(i, min(i + 1000, n))))
        setup += ["CREATE INDEX i%d ON t (%s)" % (i, ", ".join(ix)) for i, ix in enumerate(indexes)]
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "t.db")

            def run(sql):
                p = subprocess.run([a.bin, "--json", db], input=sql + ";\n", capture_output=True, text=True)
                return p.stdout.splitlines() or [p.stderr[:500]]

            for s in setup:
                lite.execute(s)
            run(";\n".join(setup))
            for _ in range(a.queries):
                if r.random() < 0.05:
                    c = r.choice("abcde")
                    q = r.choice(["UPDATE t SET %s = %s WHERE id = %d" % (c, value(r, c), r.randrange(1, n)), "DELETE FROM t WHERE id %% 997 = %d" % r.randrange(997),
                                  "INSERT INTO t (a, b) VALUES (%s, %s)" % (value(r, "a"), value(r, "b"))])
                else:
                    q = query(r, indexes, n)
                want = [list(x) for x in lite.execute(q).fetchall()]
                line = run(q)[0]
                total += 1
                try:
                    got = json.loads(line)
                except ValueError:
                    got = {"ok": False}
                if not got["ok"] or repr(got.get("rows", [])) != repr(want):
                    bad += 1
                    if bad <= 5:
                        print("seed %d: indexes %s, %d rows\n  %s\n  minidb %s\n  sqlite %s" % (seed, indexes, n, q, line[:300], str(want)[:300]))
    print("%d queries, %d differ" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
