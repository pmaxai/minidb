#!/usr/bin/env python3
"""Random aggregate calls with ORDER BY inside the parentheses
(group_concat / string_agg / sum / total / avg / count / min / max, with
and without DISTINCT, over GROUP BY or the whole table) compared with
SQLite (3.44+ syntax). Reals are compared to 1e-9.

usage: tools/probe_aggorder.py [--bin ./minidb] [--seed 1] [--n 300]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

COLS = ["a", "b", "c", "a||c", "a+1"]
AGGS = ["group_concat(%s%s%s)", "string_agg(%s%s, '-'%s)", "sum(%s%s%s)", "total(%s%s%s)",
        "avg(%s%s%s)", "count(%s%s%s)", "min(%s%s%s)", "max(%s%s%s)"]


def order_by(rnd):
    terms = []
    for _ in range(rnd.randint(1, 3)):
        t = rnd.choice(COLS + ["rowid", "-rowid", "length(c)"])
        t += rnd.choice(["", " ASC", " DESC"]) + rnd.choice(["", "", " NULLS FIRST", " NULLS LAST"])
        terms.append(t)
    return " ORDER BY " + ", ".join(terms)


def make_queries(rnd, n):
    rows = []
    for _ in range(30):
        a = rnd.choice(["NULL", str(rnd.randint(-3, 5)), str(rnd.randint(0, 4)) + ".5", "'x%d'" % rnd.randint(0, 3)])
        b = rnd.choice(["NULL", str(rnd.randint(0, 4)), "'k%d'" % rnd.randint(0, 2)])
        c = rnd.choice(["NULL", "'p'", "'q'", "'r'"])
        rows.append("(%s,%s,%s)" % (a, b, c))
    setup = ["CREATE TABLE t(a, b, c TEXT)", "INSERT INTO t VALUES " + ",".join(rows)]
    qs = []
    for _ in range(n):
        f = rnd.choice(AGGS)
        two_args = f.startswith("string_agg")
        if f.startswith("group_concat") and rnd.random() < 0.4:
            f = "group_concat(%s%s, " + rnd.choice(["'/'", "c", "NULL"]) + "%s)"
            two_args = True
        d = "" if two_args else rnd.choice(["", "DISTINCT "])  # DISTINCT takes one argument
        expr = f % (d, rnd.choice(COLS), order_by(rnd))
        g = rnd.choice(["", " GROUP BY c", " GROUP BY b"])
        if g:
            qs.append("SELECT %s, %s FROM t%s ORDER BY 1" % (g.split()[-1], expr, g))
        else:
            qs.append("SELECT %s FROM t" % expr)
    return setup, qs


def same(got, exp):
    if len(got) != len(exp):
        return False
    for r1, r2 in zip(got, exp):
        for x, y in zip(r1, r2):
            if isinstance(x, float) and isinstance(y, (int, float)):
                if abs(x - y) > 1e-9 * max(1.0, abs(y)):
                    return False
            elif x != y:
                return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=300)
    args = ap.parse_args()
    setup, qs = make_queries(random.Random(args.seed), args.n)
    db = sqlite3.connect(":memory:")
    for s in setup:
        db.execute(s)
    sql = ";\n".join(setup + qs) + ";\n"
    out = subprocess.run([args.bin, "--json"], input=sql.encode(), capture_output=True).stdout.decode().splitlines()
    bad = 0
    for i, q in enumerate(qs):
        got = json.loads(out[len(setup) + i])
        try:
            exp = [list(r) for r in db.execute(q).fetchall()]
        except sqlite3.Error as e:
            exp = "error: %s" % e
        ok = got.get("ok") and isinstance(exp, list) and same(got["rows"], exp)
        ok = ok or (not got.get("ok") and not isinstance(exp, list))
        if not ok:
            bad += 1
            if bad <= 5:
                print("DIFF", q, "\n  minidb", got, "\n  sqlite", exp)
    print("queries", len(qs), "differ", bad)
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
