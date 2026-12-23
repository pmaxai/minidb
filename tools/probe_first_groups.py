#!/usr/bin/env python3
"""The first page of a query that needs only the first rows of an index or of
the rowid: SELECT DISTINCT … ORDER BY … LIMIT, GROUP BY … LIMIT (also DESC,
HAVING, several columns, prefixes) and running totals (window functions over
the rows so far) with LIMIT and OFFSET. Tables of some thousand rows with
random indexes, NULLs and WHERE terms, against sqlite3, row order included.
Exit 1 on a difference.

usage: tools/probe_first_groups.py [--bin B] [--seed S] [--rounds N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys


def table(r, n):
    ka, kb = r.choice([5, 300, 2000]), r.choice([3, 40])
    out = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL)"]
    for i in range(3):
        if r.random() < 0.7:
            out.append("CREATE INDEX i%d ON t(%s)" % (i, r.choice(["a", "b", "a, b", "b, a", "c", "a, c"])))
    # half the tables: texts that differ only after their first 8 bytes
    text = r.choice(["w%d", "2026-12-%02d"])
    rows = []
    for _ in range(n):
        a = "NULL" if r.random() < 0.05 else str(r.randint(0, ka))
        b = "NULL" if r.random() < 0.05 else "'%s'" % (text % r.randint(0, kb))
        rows.append("(%s, %s, %s)" % (a, b, r.randint(0, 400) / 4))
    out.append("INSERT INTO t(a, b, c) VALUES " + ", ".join(rows))
    return out


def query(r, n):
    limit = "LIMIT %d%s" % (r.choice([1, 3, 10, 50]), r.choice(["", " OFFSET 2", " OFFSET 30"]))
    d = r.choice(["", " DESC"])
    c = r.choice("abc")
    x, y = r.sample("abc", 2)
    w = r.choice(["", "", " WHERE %s > %s" % (c, r.choice(["5", "'w2'", "100", "'2026-12-05'"])),
                  " WHERE %s IS NOT NULL" % x, " WHERE id > %d" % r.randint(0, n),
                  " WHERE id %% %d = 1" % r.choice([2, 3, 40, 900]), " WHERE length(%s) > %d" % (x, r.randint(1, 3)), " WHERE %s IN (SELECT %s FROM t WHERE id %% 9 = 4)" % (x, x)])
    order = "ORDER BY id" + d
    return r.choice([
        f"SELECT DISTINCT {c} FROM t{w} ORDER BY {c}{d} {limit}",
        f"SELECT DISTINCT {x}, {y} FROM t{w} ORDER BY {x}{d}, {y}{d} {limit}",
        f"SELECT DISTINCT {x}, {y} FROM t{w} ORDER BY {y}{d}, {x} {limit}",
        f"SELECT {c}, count(*), min(id), max(b) FROM t{w} GROUP BY {c} ORDER BY {c}{d} {limit}",
        f"SELECT {c}, sum(id) FROM t{w} GROUP BY {c} {limit}",
        f"SELECT {x}, {y}, count(*) FROM t{w} GROUP BY {x}, {y} ORDER BY {x}{d}, {y}{d} {limit}",
        f"SELECT {x}, {y}, count(*) FROM t{w} GROUP BY {x}, {y} ORDER BY {x} {limit}",
        f"SELECT {c}, count(*) FROM t{w} GROUP BY {c} HAVING count(*) > 2 ORDER BY {c}{d} {limit}",
        f"SELECT id, sum(a) OVER ({order}), row_number() OVER ({order}), lag(b) OVER ({order}) FROM t{w} {order} {limit}",
        f"SELECT id, sum(a) OVER ({order} ROWS 3 PRECEDING), max(c) OVER ({order} ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING) FROM t{w} {order} {limit}",
        f"SELECT id, count(*) OVER ({order}), first_value(b) OVER ({order}), lead(a) OVER ({order}) FROM t{w} ORDER BY id {limit}",
        f"SELECT id, sum(a) OVER (ORDER BY id RANGE BETWEEN 5 PRECEDING AND 1 PRECEDING), last_value(b) OVER ({order}) FROM t{w} ORDER BY id {limit}",
        f"SELECT id, ntile(4) OVER (ORDER BY id), sum(a) OVER (PARTITION BY b ORDER BY id) FROM t{w} ORDER BY id {limit}",
    ])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    args = ap.parse_args()
    bad = total = 0
    for seed in range(args.seed, args.seed + args.rounds):
        r = random.Random(seed)
        n = r.choice([1100, 2500, 6000])
        setup = table(r, n)
        script = setup + [query(r, n) for _ in range(25)]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(script):
            bad += 1
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(script)))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for sql, line in zip(script, out):
            total += 1
            want = [list(row) for row in db.execute(sql)]
            got = json.loads(line)
            if got["ok"] and got.get("rows", []) == want:
                continue
            bad += 1
            if bad < 5:
                print("seed %d: %s\n  %s\n  sqlite %s\n  minidb %s" % (seed, "; ".join(setup[:-1]), sql, str(want)[:200], line[:200]))
    print("%d statements, %d differ" % (total, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
