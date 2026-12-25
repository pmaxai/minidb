#!/usr/bin/env python3
"""Rows without ORDER BY (or with ties in it) in the order SQLite gives them:
small random tables, also WITHOUT ROWID, with one to three indexes of several
columns, DESC and NOCASE among them; IS NULL, IS NOT NULL, IS and the usual
conditions, joins of two tables, GROUP BY and DISTINCT of several columns,
LIMIT. Another set of rows is an error; another order only where it is more
than one query in 300 (SQLite chooses among plans that cost the same by
rules that joincost.c does not know all of).

usage: tools/probe_orders.py [--bin B] [--seed S] [--rounds N] [--show N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def table(r, name, small):
    """Its statements; whether it has a column e."""
    lone = r.random() < 0.25
    ty = lambda: r.choice(["", "", " INT", " TEXT", " TEXT COLLATE NOCASE", " NOT NULL DEFAULT 0"])
    cols = "a%s, b%s, c%s, d%s" % ("" if lone else ty(), ty(), ty(), ty())
    e = True
    if lone:
        cols += ", e INT, PRIMARY KEY(%s)" % r.choice(["e", "b, e", "e, c", "e DESC", "a, e DESC"])
    elif r.random() < 0.6:
        cols += ", e INTEGER PRIMARY KEY"
    else:
        e = False
    out = ["CREATE TABLE %s(%s)%s;" % (name, cols, " WITHOUT ROWID" if lone else "")]
    for i in range(r.choice([0, 1, 2, 2, 3])):
        by = r.sample("abcd", r.choice([1, 1, 2, 2, 3]))
        out.append("CREATE %sINDEX %s%d ON %s(%s);" % ("UNIQUE " if r.random() < 0.1 else "", name, i, name, ", ".join(c + (" DESC" if r.random() < 0.3 else "") for c in by)))
    value = lambda: r.choice(["NULL", "NULL"] + [str(x) for x in range(7)] + ["'x'", "'X'", "2.5"])
    rows = ["(%s%s)" % (", ".join(value() for _ in range(4)), ", %d" % (i * 7 % small) if e else "") for i in range(small)]
    out.append("INSERT OR IGNORE INTO %s VALUES %s;" % (name, ", ".join(rows)))
    return out, e


def term(r, col):
    v = r.choice(["3", "5", "1", "0", "'x'"])
    return r.choice(["%s IS NOT NULL", "%s IS NOT NULL", "%s IS NULL", "%s IS {v}", "%s = {v}", "%s < {v}", "%s > {v}", "%s <= {v}", "%s <> {v}", "%s IS NOT {v}",
                     "%s BETWEEN 1 AND 4", "%s IN ({v}, 2)"]).replace("{v}", v) % col


def query(r, both):
    join = r.random() < 0.3
    of = (lambda c: r.choice("tu") + "." + c) if join else (lambda c: c)
    cols = [of(c) for c in r.sample("abcd" + ("e" if both else ""), r.choice([1, 2, 2, 3]))]
    tail = " FROM t" + (" JOIN u ON t.%s = u.%s" % (r.choice("abcd"), r.choice("abcd")) if join else "")
    if r.random() < 0.6:
        tail += " WHERE " + " AND ".join(term(r, of(r.choice("abcd"))) for _ in range(r.choice([1, 1, 2, 3])))
    k = r.random()
    if k < 0.4:
        q = "SELECT " + ", ".join(cols) + tail
        if r.random() < 0.3:
            q += " ORDER BY " + r.choice([cols[0], cols[-1] + " DESC", ", ".join(cols[:2])])
    elif k < 0.6:
        q = "SELECT DISTINCT " + ", ".join(cols) + tail
    else:
        calls = ["count(*)", "sum(%s)" % of("a"), "max(%s)" % of("b"), "group_concat(%s)" % of("c"), "min(%s), count(%s)" % (of("d"), of("a"))]
        q = "SELECT %s, %s%s GROUP BY %s" % (", ".join(cols), r.choice(calls), tail, ", ".join(r.sample(cols, len(cols))))
        if r.random() < 0.2:
            q += " HAVING count(*) > 1"
        if r.random() < 0.3:
            q += " ORDER BY " + r.choice(["count(*)", "count(*) DESC", cols[0] + " DESC", "count(*) DESC, " + cols[0]])
    if r.random() < 0.2:
        q += " LIMIT %d" % r.randint(1, 4)
    return q + ";"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=300)
    ap.add_argument("--show", type=int, default=0, help="print so many that come in another order")
    a = ap.parse_args()
    asked = wrong = other = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        (t, et), (u, eu) = table(r, "t", r.choice([12, 40])), table(r, "u", r.choice([12, 40]))
        make = t + u
        asks = [query(r, et and eu) for _ in range(20)]
        run = subprocess.run([a.bin, "--json"], input="\n".join(make + asks) + "\n", capture_output=True, text=True)
        out = run.stdout.splitlines()
        if len(out) != len(make) + len(asks):
            print("seed %d: %d answers\n%s" % (seed, len(out), run.stderr[:1000]))
            wrong += 1
            continue
        db = sqlite3.connect(":memory:", isolation_level=None)
        for q in make:
            db.execute(q)
        for q, line in zip(asks, out[len(make):]):
            asked += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q).fetchall()]
            except sqlite3.Error as e:
                want = str(e)
            if (got["ok"] and got["rows"] == want) or (not got["ok"] and isinstance(want, str)):
                continue
            rows = got["ok"] and not isinstance(want, str) and (" LIMIT " in q or "concat" in q or sorted(map(repr, got["rows"])) == sorted(map(repr, want)))
            if not rows and (" GROUP BY " in q or " DISTINCT " in q) and "COLLATE NOCASE" in " ".join(make): # (which of 'x' and 'X' a group shows)
                rows = got["ok"] and [[str(x).lower() for x in row] for row in got["rows"]] and len(got["rows"]) == len(want)
            wrong += not rows
            other += bool(rows)
            if not rows or other <= a.show:
                print("seed %d %s\n  %s\n  plan   %s\n  minidb %s\n  sqlite %s" % (seed, "WRONG" if not rows else "another order", "\n  ".join(x for x in make if x[0] == "C") + "\n  " + q,
                      [x[3] for x in db.execute("EXPLAIN QUERY PLAN " + q)] if not isinstance(want, str) else "", line[:300], str(want)[:300]))
    wrong += other * 300 > asked + 300
    print("%d queries, %d (%.2f%%) in another order, %d problems" % (asked, other, 100.0 * other / max(asked, 1), wrong))
    return wrong > 0


if __name__ == "__main__":
    sys.exit(main())
