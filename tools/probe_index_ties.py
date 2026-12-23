#!/usr/bin/env python3
"""The order of rows that SQL leaves open, on one small table with random
indexes: ties in ORDER BY (also of window functions, with LIMIT or
`rn <= N`) and rows without ORDER BY must come as from sqlite3, which reads
them by the index its planner picks (covering.c one_table). Prints how many
queries give exactly sqlite3's rows; exit 1 below 99%.

usage: tools/probe_index_ties.py [--bin B] [--seed S] [--rounds N] [--rows N] [--show N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def query(r):
    order = r.choice(["a", "a DESC", "b", "b DESC", "c DESC", "a, b", "a DESC, b DESC", "a DESC, b", "c", "b, c DESC", "b COLLATE BINARY DESC, a"])
    where = r.choice(["", "", " WHERE id > 5", " WHERE a > 3", " WHERE a IN (2, 7)", " WHERE b = 'x'", " WHERE c > 1"])
    cols = r.choice(["id", "id", "id, a", "id, b"])
    k = r.random()
    if k < 0.1:
        return "none", "SELECT %s FROM t%s%s" % (cols, where, r.choice(["", " LIMIT 7"]))
    if k < 0.5:
        return "order", "SELECT %s FROM t%s ORDER BY %s%s" % (cols, where, order, r.choice(["", " LIMIT 9"]))
    f = r.choice(["row_number()", "rank()", "lag(id)", "sum(id)", "count(*)"])
    q = "SELECT %s, %s OVER (%sORDER BY %s) AS rn FROM t%s" % (cols, f, r.choice(["", "", "PARTITION BY b ", "PARTITION BY a "]), order, where)
    if k < 0.7:
        return "window limit", q + " LIMIT %d" % r.choice([1, 5, 15])
    if k < 0.85 and f in ("row_number()", "rank()"):
        return "window rn", "SELECT * FROM (%s) WHERE rn <= %d" % (q, r.choice([1, 3]))
    return "window", q


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=200)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--show", type=int, default=3)
    a = ap.parse_args()
    kinds = {}
    shown = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        rows = a.rows or r.choice([20, 200])
        nocase = r.random() < 0.5
        start = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT%s, c REAL)" % (" COLLATE NOCASE" if nocase else ""),
                 "INSERT INTO t VALUES " + ",".join("(%d,%s,'%s',%s)" % (i, r.choice(["NULL"] + [str(r.randint(0, 9))] * 9), r.choice("xyXYz" if nocase else "xyz"), r.choice([1, 2, 3.5])) for i in range(1, rows + 1))]
        for i, c in enumerate(["a", "b", "a, b", "b, a", "c", "c DESC, a", "b COLLATE BINARY"]):
            if r.random() < 0.3:
                start.append("CREATE INDEX i%d ON t(%s)" % (i, c))
        qs = [query(r) for _ in range(40)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(start + [q for _, q in qs]) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:")
        for s in start:
            db.execute(s)
        for (kind, q), line in zip(qs, out):
            n = kinds.setdefault(kind, [0, 0])
            n[1] += 1
            want, got = [list(x) for x in db.execute(q)], json.loads(line).get("rows")
            if got == want:
                n[0] += 1
            elif shown < a.show:
                shown += 1
                print("seed %d (%s): %s\n   got  %s\n   want %s" % (seed, "; ".join(s.split(" ON ")[1] for s in start[2:]), q, str(got)[:200], str(want)[:200]))
    same, all_ = (sum(v[i] for v in kinds.values()) for i in (0, 1))
    print("%d queries, %d (%.2f%%) with sqlite3's rows in its order: %s" % (all_, same, 100 * same / all_, ", ".join("%s %d/%d" % (k, *v) for k, v in sorted(kinds.items()))))
    sys.exit(1 if same < 0.99 * all_ else 0)


if __name__ == "__main__":
    main()
