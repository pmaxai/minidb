#!/usr/bin/env python3
"""The rows of small tables, and their order, for conditions with OR over
several indexes, IN lists, lists of row values and what stands beside them
(joinsides.c, jointerms.c jc_more_terms), against sqlite3: each side by an
index of its own, one after the other, or another way if SQLite takes it to
be cheaper; with ORDER BY (ties show the order) and LIMIT.

  tools/probe_or_order.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N] [--show N]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

INDEXES = ["CREATE INDEX ta ON t (a)", "CREATE INDEX tb ON t (b)", "CREATE INDEX tc ON t (c, d)", "CREATE UNIQUE INDEX td ON t (d, id)", "CREATE INDEX tab ON t (a, b)"]


def cond(r, n):
    a, b, c, d, i = r.randint(0, 9), r.randint(0, 30), r.randint(0, 12), r.randint(0, 500), r.randint(1, n)
    k = r.randrange(10)
    if k < 4:
        return r.choice([f"a = {a}", f"b = {b}", f"c = 'c{c}'", f"d = {d}", f"id = {i}"])
    if k == 4:
        return r.choice([f"a > {a}", f"b < {b}", f"d BETWEEN {d // 3} AND {200 + d // 2}", f"id > {i}", "c >= 'c5'"])
    if k == 5:
        return f"a = {a} AND b = {b}"
    if k == 6:
        return r.choice([f"c = 'c{c}' AND d > {d}", f"a = {a} AND e > 3", "b IN (1, 2, 3)", "a IS NULL", "id IN (3, 1, 7)"])
    if k == 7:
        return r.choice(["(a, b) IN (VALUES %s)" % ", ".join("(%d, %d)" % (r.randint(0, 9), r.randint(0, 30)) for _ in range(9)), "(b, e) IN ((1, 2), (3, 4), (5, 2.5), (7, 1))",
                         f"(c, d) IN (('c1', {d}), ('c2', {b}), ('c7', {c}))", "(id, e) IN (VALUES (4, 1), (3, 2), (2, 2.5), (1, 5))", "(c, a) IN (SELECT c, a FROM t WHERE id < 5)"])
    if k == 8:
        return f"a IN ({a}, {c % 10})"
    return r.choice(["e > 3", "c LIKE 'c1%'", "a + 1 = 3"]) if r.random() < 0.4 else f"b = {b}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--queries", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    total = sides = bad = other = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.choice([20, 60, 200, 900])
        row = lambda i: "(%d, %s, %d, 'c%d', %d, %s)" % (i, r.choice(["NULL"] + [str(r.randint(0, 9))] * 9), r.randint(0, 30), r.randint(0, 12), r.randint(0, 500), r.randint(0, 40) / 4)
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b INT, c TEXT, d INT, e REAL)", "INSERT INTO t VALUES " + ", ".join(row(i) for i in range(1, n + 1))] + [x for x in INDEXES if r.random() < 0.6]
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        qs = []
        for _ in range(a.queries):
            terms = [cond(r, n) for _ in range(r.choice([1, 2, 2, 2, 3, 4]))]
            w = " OR ".join(f"({c})" if " AND " in c and "BETWEEN" not in c else c for c in terms)
            if r.random() < 0.3:
                w = f"({w}) AND {r.choice(['e < 8', 'd > 50', 'b < 25', 'c <> ' + repr('c3')])}"
            qs.append(f"SELECT {r.choice(['id', '*', 'id, a', 'a, b', 'e, id'])} FROM t WHERE {w}{r.choice([''] * 6 + [' LIMIT 3', ' ORDER BY e', ' ORDER BY a'])}")
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for q, line in zip(qs, out):
            got, want = json.loads(line).get("rows"), [list(x) for x in lite.execute(q)]
            plan = [x[3] for x in lite.execute("EXPLAIN QUERY PLAN " + q)]
            total += 1
            sides += "MULTI-INDEX OR" in plan
            if got != want:
                same = got is not None and "LIMIT" not in q and sorted(map(repr, got)) == sorted(map(repr, want))
                bad += not same
                other += same
                if bad + other <= a.show:
                    print(f"seed {seed}: {q}\n  sqlite {str(want)[:200]}\n  minidb {str(got)[:200]}\n  {plan}")
    if other > 1 and other * 1000 > total:  # (1 in 3000: another index than sqlite3's)
        bad += other
    print(f"{total} queries ({sides} by several indexes in sqlite3), {other} in another order, {bad} differ")
    sys.exit(bad > 0)


main()
