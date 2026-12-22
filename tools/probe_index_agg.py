#!/usr/bin/env python3
"""count / sum / total / avg / min / max over ranges of an index, asked often
enough that the values are kept in the index's order with running sums
(src/ordcopy.c): integers with and without NULLs, near overflow, reals,
texts, mixed columns; the table changes in between. Against sqlite3.
Exit 1 on a difference.

usage: tools/probe_index_agg.py [--bin B] [--seed S] [--rounds N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def row(r):
    return "(%s, %d, %s, %s, %s, %s, %s)" % (
        r.choice(["NULL"] + [str(r.randint(0, 300))] * 30), r.randint(-50, 50), r.choice(["NULL", str(r.randint(-9, 9))]),
        r.choice([str(r.randint(-2**62, 2**62)), "3"]), round(r.uniform(-100, 100), 3), r.choice(["'t%d'" % r.randint(0, 40), "NULL"]),
        r.choice(["1", "2.5", "'7'", "'x'", "NULL", "x'00ff'"]))


def script(r):
    n = r.choice([300, 3000, 6000])
    out = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k INT, a INT, b INT, big INT, c REAL, s TEXT, m)",
           "CREATE INDEX t_k ON t (k)", "CREATE INDEX t_c ON t (c, a)"]
    out.append("INSERT INTO t (k, a, b, big, c, s, m) VALUES " + ", ".join(row(r) for _ in range(n)))
    for _ in range(r.randint(2, 4)):
        # (an index is sorted the second time it is wanted: before, a tie of
        # max(s), id would go to the first row of the table, not of the index)
        out += ["SELECT count(*) FROM t WHERE k > 5", "SELECT count(*) FROM t WHERE c > 5"] * 2
        for _ in range(r.randint(5, 40)):
            calls = [r.choice(["count(*)", "count(b)", "sum(a)", "sum(b)", "total(b)", "avg(a)", "avg(b)", "min(a)", "max(b)", "sum(c)", "avg(c)",
                               "min(s)", "max(s)", "count(m)", "sum(m)", "min(m)", "sum(big)", "total(big)", "count(big)", "sum(k)"]) for _ in range(r.randint(1, 4))]
            lo = r.randint(0, 290)
            where = r.choice(["k BETWEEN %d AND %d" % (lo, lo + r.randint(0, 150)), "k > %d" % lo, "k < %d" % lo, "k = %d" % lo,
                              "c > %d AND c <= %d" % (lo - 150, lo - 100), "k BETWEEN %d AND %d" % (lo, lo + 60)])
            bare = r.choice(["", "", ", id"]) if len(calls) == 1 and calls[0][:3] in ("min", "max") else ""
            out.append("SELECT %s%s FROM t WHERE %s" % (", ".join(calls), bare, where))
        out.append(r.choice(["DELETE FROM t WHERE id = %d" % r.randint(1, n), "UPDATE t SET a = a + 1 WHERE k = %d" % r.randint(0, 300),
                             "INSERT INTO t (k, a, b, big, c, s, m) VALUES " + row(r), "UPDATE t SET b = NULL WHERE id < 9", "DELETE FROM t WHERE k < 20",
                             "UPDATE t SET k = 5 WHERE id = 7"]))
    return out


def same(a, b):
    if isinstance(a, float) and isinstance(b, (int, float)) or isinstance(b, float) and isinstance(a, int):
        return a == b or abs(a - b) <= 1e-9 * max(abs(a), abs(b))
    return type(a) is type(b) and a == b


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    a = ap.parse_args()
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        st = script(random.Random(seed))
        out = subprocess.run([a.bin, "--json"], input=";\n".join(st) + ";\n", capture_output=True, text=True).stdout.splitlines()
        db = sqlite3.connect(":memory:", isolation_level=None)
        for sql, line in zip(st, out + ['{"ok": null}'] * (len(st) - len(out))):
            total += 1
            got = json.loads(line)
            try:
                want = [[{"blob": v.hex()} if isinstance(v, bytes) else v for v in x] for x in db.execute(sql)]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str) or not got["ok"]:
                ok = isinstance(want, str) and got["ok"] is False
            else:
                rows = got.get("rows", [])
                ok = len(rows) == len(want) and all(len(x) == len(y) and all(map(same, x, y)) for x, y in zip(want, rows))
            if not ok:
                bad += 1
                if bad < 5:
                    print("seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, sql[:200], str(want)[:200], line[:200]))
    print("%d statements, %d differ" % (total, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
