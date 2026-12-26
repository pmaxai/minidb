#!/usr/bin/env python3
"""ORDER BY … LIMIT over joins whose outermost table is walked in the order
of an index (covering.c scan_walk_for) against sqlite3: tables of a few
thousand rows, ties, NULLs, ASC and DESC, further ORDER BY terms, ranges
and conditions on either table, LEFT JOINs, OFFSET. The ORDER BY ends
with the rowids in half of the queries (then the rows must be the same,
in order); else the sorted keys must be, and the rows as from sqlite3 are
counted. Exit 1 on a wrong answer.

usage: tools/probe_join_topk.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N] [--orders N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r, rows):
    n, m = rows or r.choice([1500, 5000, 9000]), r.randint(5, rows or 400)
    kinds, days = r.randint(1, 30), r.choice([7, 60, 900, 20000] if not rows else [3, 7, 60])
    null = r.choice([0, 0, 0.1, 0.9])
    out = ["CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day %s, kind TEXT, amount REAL)" % r.choice(["TEXT", "INT", "REAL"]),
           "CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, vip INT)", "CREATE TABLE t (oid INT, tag TEXT)"]
    day = lambda: "NULL" if r.random() < null else str(r.randint(1, days))
    row = lambda k: "(%d, %d, %s, 'k%d', %d.5)" % (k, r.randint(1, m + 2), day(), r.randint(0, kinds), r.randint(1, 99))
    out.append("INSERT INTO o VALUES " + ", ".join(row(k) for k in range(1, n + 1)))
    out.append("INSERT INTO c VALUES " + ", ".join("(%d, 'n%d', %d)" % (k, r.randint(1, 50), k % 7 == 0) for k in range(1, m + 1)))
    out.append("INSERT INTO t VALUES " + ", ".join("(%d, 't%d')" % (r.randint(1, n + 5), r.randint(1, 9)) for k in range(n // 2)))
    out.append("CREATE INDEX o_day ON o (day%s)" % r.choice(["", ", kind", ", cust", ", amount"]))
    if r.random() < 0.6:
        out.append("CREATE INDEX o_cust ON o (cust)")
    if r.random() < 0.6:
        out.append("CREATE INDEX t_oid ON t (oid)")
    if r.random() < 0.3:
        out.append("CREATE INDEX o_kind ON o (kind)")
    return out, days


def query(r, days):
    left = r.choice(["JOIN", "LEFT JOIN"])
    frm = r.choice(["o %s c ON c.id = o.cust" % left, "c JOIN o ON c.id = o.cust", "o %s t ON t.oid = o.id" % left,
                    "o %s c ON c.id = o.cust LEFT JOIN t ON t.oid = o.id" % left, "o JOIN c ON c.id = o.cust AND c.vip = 1"])
    ids = ["o.id"] + (["c.id"] if " c " in " " + frm + " " or frm.startswith("c ") else []) + (["t.rowid"] if " t " in frm else [])
    w = [r.choice(["o.kind = 'k1'", "o.kind <> 'k1'", "o.day > %d" % r.randint(0, days), "o.day BETWEEN %d AND %d" % (r.randint(0, days), r.randint(0, days)),
                   "o.amount > 50", "o.id % 3 = 1", "o.day IS NOT NULL", "o.kind IN ('k2', 'k3')", "o.amount > 1000"]) for _ in range(r.choice([0, 0, 1, 1, 2]))]
    if "c." in frm and r.random() < 0.3:
        w.append(r.choice(["c.vip = 1", "c.name = 'n3'", "c.name IS NULL"]))
    desc = r.choice(["", " DESC"])
    keys = ["o.day" + desc + r.choice(["", "", "", " NULLS FIRST", " NULLS LAST"])] + r.choice([[], [], ["o.kind"], ["o.amount DESC"], ["o.id" + desc]])
    full = r.random() < 0.5
    if full:
        keys += [i for i in ids if i not in [k.split()[0] for k in keys]]
    lim = " LIMIT %d" % r.choice([1, 2, 5, 10, 40, 300, 3000]) + r.choice(["", "", " OFFSET %d" % r.randint(0, 60)])
    cols = ", ".join([k.split()[0] for k in keys] + ids + ["o.cust"])
    return "SELECT %s FROM %s%s ORDER BY %s%s" % (cols, frm, " WHERE " + " AND ".join(w) if w else "", ", ".join(keys), lim), len(keys), full


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0, help="rows of the largest table (default: 1500 to 9000)")
    ap.add_argument("--orders", type=int, default=0, metavar="N", help="shows so many queries whose equal rows come in another order")
    a = ap.parse_args()
    total = wrong = same = open_ones = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start, days = setup(r, a.rows)
        qs = [query(r, days) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(start + [q[0] for q in qs]) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in start:
            db.execute(s)
        for (q, nkeys, full), line in zip(qs, out):
            total += 1
            want = [list(x) for x in db.execute(q)]
            got = json.loads(line).get("rows")
            if not full:
                open_ones += 1
                same += got == want
                if got != want and open_ones - same <= a.orders:
                    print("ORDER seed %d: %s\n   %s\n   %s\n   sqlite %s\n   minidb %s" % (seed, q, [s for s in start if "INDEX" in s], [x[3] for x in db.execute("EXPLAIN QUERY PLAN " + q)], str(want)[:400], str(got)[:400]))
            if got is None or (got != want if full else [x[:nkeys] for x in got] != [x[:nkeys] for x in want]):
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, str(want)[:300], line[:300]))
    print("%d queries, %d wrong; ties left open in %d: %d (%.1f%%) in the same order" % (total, wrong, open_ones, same, 100.0 * same / max(open_ones, 1)))
    sys.exit(1 if wrong or total < a.rounds * a.queries else 0)


if __name__ == "__main__":
    main()
