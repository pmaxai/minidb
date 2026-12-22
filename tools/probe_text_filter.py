#!/usr/bin/env python3
"""WHERE terms that the column copies decide (colcache.h: numbers, texts by
their first 8 bytes, IS [NOT] NULL), on full scans, index ranges, rowid
ranges and backwards: random queries over a table of some thousand rows
(texts shorter and longer than 8 bytes, with NUL bytes, columns with mixed
types) that changes in between, against sqlite3 (as sets, or in order with
ORDER BY … id) and against MINIDB_FILTER_SCAN=rows (the same order).
Exit 1 on a difference.

usage: tools/probe_text_filter.py [--bin B] [--seed S] [--rounds N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

SHORT = ["open", "paid", "sent", "a", "", "b", "zz", "openopen", "openope", "OPEN", "é", "12", "5"]
LONG = ["openopenx", "openopen1", "openopeny long", "a longer text", "zzzzzzzzzzzz"]


def lit(r, kind):
    k = r.random()
    if k < 0.1:
        return "NULL"
    if kind == "short":
        return "'%s'" % r.choice(SHORT)
    if kind == "long":
        return "'%s'" % r.choice(SHORT + LONG * 2)
    if k < 0.4:
        return str(r.choice([5, 12, 0, -3, 7.5, 12.0]))
    if k < 0.5:
        return "x'6f70656e'"
    if k < 0.55:
        return "'open' || char(0)"
    if k < 0.6:
        return "'open' || char(0) || 'x'"
    return "'%s'" % r.choice(SHORT + LONG)


COLS = {"s": "short", "l": "long", "m": "mixed", "v": "mixed"}


def term(r):
    k = r.random()
    if k < 0.2:
        return "%s IS %sNULL" % (r.choice("slmvn"), r.choice(["", "NOT "]))
    if k < 0.35:
        return "n %s %d" % (r.choice(["<", ">", "=", "<>", ">=", "<="]), r.randint(0, 50))
    if k < 0.45:
        return "id %s %d" % (r.choice(["<", ">", ">="]), r.randint(0, 5000))
    if k < 0.5:
        return "length(l) > 5"
    c = r.choice("sslmv")
    v = lit(r, COLS[c])
    op = r.choice(["=", "=", "=", "<>", "<", "<=", ">", ">="])
    t = "%s %s %s" % ((c, op, v) if r.random() < 0.85 else (v, op, c))
    return t + (" COLLATE NOCASE" if r.random() < 0.05 else "")


def query(r):
    w = " AND ".join(term(r) for _ in range(r.choice([1, 1, 2, 2, 3])))
    if r.random() < 0.1:
        w = "(%s) OR %s" % (w, term(r))
    k = r.random()
    if k < 0.35:
        return "SELECT count(*), sum(n), min(id), max(id), count(s) FROM t WHERE %s" % w, True
    if k < 0.45:
        return "SELECT s, count(*) FROM t WHERE %s GROUP BY s ORDER BY s" % w, True
    if k < 0.75:
        o = r.choice(["id", "id DESC", "n, id", "n DESC, id DESC", "s, id", "l DESC, id"])
        return "SELECT id, s, n FROM t WHERE %s ORDER BY %s LIMIT %d OFFSET %d" % (w, o, r.choice([1, 5, 100]), r.choice([0, 0, 3, 200])), True
    return "SELECT id FROM t WHERE %s" % w, False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    a = ap.parse_args()
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        stmts = [("CREATE TABLE t (id INTEGER PRIMARY KEY, s TEXT, l TEXT, m, v INT, n INT)", False)]
        for _ in range(5):
            rows = ", ".join("(%s, %s, %s, %s, %s)" % (lit(r, "short"), lit(r, "long"), lit(r, "mixed"), lit(r, "mixed"),
                                                       r.choice(["NULL"] + [str(r.randint(0, 50))] * 9)) for _ in range(900))
            stmts.append(("INSERT INTO t (s, l, m, v, n) VALUES " + rows, False))
        for c in "snlm":
            if r.random() < 0.4:
                stmts.append(("CREATE INDEX x_%s ON t (%s)" % (c, c + r.choice(["", ", n", ", s"]) if c not in "ns" else c), False))
        for _ in range(60):
            if r.random() < 0.12:
                c = r.choice("slmv")
                stmts.append((r.choice(["UPDATE t SET %s = %s WHERE id %% 37 = %d" % (c, lit(r, COLS[c]), r.randint(0, 36)),
                                        "DELETE FROM t WHERE id %% 101 = %d" % r.randint(0, 100),
                                        "INSERT INTO t (s, l, n) VALUES (%s, %s, 7)" % (lit(r, "short"), lit(r, "long"))]), False))
            else:
                stmts.append(query(r))
        text = ";\n".join(s for s, _ in stmts) + ";\n"
        out = [subprocess.run([a.bin, "--json"], input=text.encode(), stdout=subprocess.PIPE, env=dict(os.environ, **e), check=False)
               .stdout.decode().splitlines() for e in ({}, {"MINIDB_FILTER_SCAN": "rows"})]
        db = sqlite3.connect(":memory:", isolation_level=None)
        if len(out[0]) != len(stmts):
            print("seed", seed, len(out[0]), "answers for", len(stmts))
            bad += 1
        for (s, ordered), o, p in zip(stmts, *out):
            total += 1
            want = [list(x) for x in db.execute(s)]
            if not s.startswith("SELECT"):
                continue
            g = json.loads(o)
            got = g.get("rows")
            if o != p or (got != want if ordered else sorted(got or []) != sorted(want)):
                bad += 1
                if bad <= 4:
                    print("DIFF seed", seed, s, "\n  minidb", o[:300], "\n  rows  ", p[:300], "\n  sqlite", str(want)[:300])
    print(total, "statements", bad, "differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
