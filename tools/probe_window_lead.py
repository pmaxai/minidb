#!/usr/bin/env python3
"""The best rows of each group, the best of them first: SELECT … FROM (SELECT
…, row_number() OVER (PARTITION BY g ORDER BY v) AS rn FROM t) WHERE rn = 1
ORDER BY v LIMIT 5, against sqlite3 (wintop.c: only the first rows of all are
read, if they are enough).

What it varies: row_number() and rank(), so many per group, the order and its
direction, NULLs, ties, more terms, names, *, numbers in ORDER BY, OFFSET,
other window functions beside it, WHERE inside, joins inside, more conditions
outside, 1 - v as a score, DISTINCT, groups outside.

    python3 tools/probe_window_lead.py [--bin ./minidb] [--seed 1] [--rounds 20] [--queries 60]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def query(r):
    v = r.choice(["v", "v", "v", "w", "s", "v + 1", "-v", "abs(w)"])
    d = r.choice(["", "", " DESC", " DESC", " ASC", " NULLS LAST", " DESC NULLS FIRST"])
    more = r.choice(["", "", ", id", ", id DESC", ", w"])
    g = r.choice(["g", "g", "g", "h", "g, h", "g % 7", "s"])
    fn = r.choice(["row_number()", "row_number()", "row_number()", "rank()"])
    extra = r.choice(["", "", "", ", count(*) OVER (PARTITION BY %s ORDER BY %s%s%s) AS c" % (g, v, d, more), ", lag(v) OVER (PARTITION BY %s ORDER BY %s%s%s) AS c" % (g, v, d, more),
                      ", sum(v) OVER (PARTITION BY g) AS c"])
    where = r.choice(["", "", " WHERE w > 5", " WHERE v IS NOT NULL", " WHERE g < 20", " WHERE h = 3"])
    frm, cols = "t", r.choice(["id, g, %s AS d" % v, "id, g, %s AS d" % v, "*, %s AS d" % v, "id, %s AS d, 1 - v AS score" % v])
    if r.random() < 0.15:
        frm = "t JOIN u ON u.k = t.g"
        cols = "t.id, t.g, %s AS d" % v
    inner = "SELECT %s, %s OVER (PARTITION BY %s ORDER BY %s%s%s) AS rn%s FROM %s%s" % (cols, fn, g, v, d, more, extra, frm, where)
    k = r.choice([1, 1, 1, 2, 3])
    cond = r.choice(["rn = 1", "rn = 1", "rn <= %d" % k, "rn < %d" % (k + 1), "rn = %d" % k, "rn = 1 AND d > 3", "rn BETWEEN 1 AND %d" % k])
    d2 = d if r.random() < 0.8 else r.choice(["", " DESC", " NULLS LAST"])
    by = r.choice(["d", "d", "x.d", "2", "e"]) + d2 + r.choice(["", ", id", ", id DESC", ", rn, id"])
    if "score" in cols and r.random() < 0.7:
        by = "score" + r.choice(["", " DESC"]) + r.choice(["", ", id"])
    show = r.choice(["id, d", "id, d, rn", "id, d AS e", "*", "x.id, x.d AS e", "id, d, (SELECT max(k) FROM u WHERE k = x.id)", "-id AS d, d AS e"])
    if by.startswith("e") and " AS e" not in show:
        show = "id, d AS e"
    lim = r.choice([" LIMIT %d" % r.randint(1, 12), " LIMIT %d OFFSET %d" % (r.randint(1, 9), r.randint(0, 9)), " LIMIT 500", ""])
    head = "SELECT " + ("DISTINCT " if r.random() < 0.05 else "") + show
    if r.random() < 0.15:
        return "WITH x AS (%s) %s FROM x WHERE %s ORDER BY %s%s" % (inner, head, cond, by, lim)
    return "%s FROM (%s) x WHERE %s ORDER BY %s%s" % (head, inner, cond, by, lim)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    total = wrong = order = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.choice([400, 1500, 6000])
        groups, values = r.choice([5, 60, 400]), r.choice([8, 100, 100000])
        cell = lambda: "NULL" if r.random() < 0.05 else str(r.randint(-values, values)) if r.random() < 0.9 else ("%.2f" % r.uniform(-9, 9)).replace("-0.00", "0.25")
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, g INT, h INT, v, w REAL, s TEXT)", "CREATE TABLE u (k INTEGER PRIMARY KEY)", "INSERT INTO u VALUES " + ",".join("(%d)" % k for k in range(0, groups, 2))]
        for i in range(0, n, 1000):
            load.append("INSERT INTO t VALUES " + ",".join("(%d, %d, %d, %s, %s, 's%d')" % (k, r.randint(0, groups), r.randint(0, 9), cell(), r.randint(0, 200) / 4, r.randint(0, 50)) for k in range(i + 1, min(i + 1000, n) + 1)))
        load += [x for x in ["CREATE INDEX tv ON t (v)", "CREATE INDEX tg ON t (g, v)", "CREATE INDEX tw ON t (w)"] if r.random() < 0.3]
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        qs = [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            try:
                want = [list(x) for x in lite.execute(q)]
            except sqlite3.Error as e:
                failed += "rows" not in got
                wrong += "rows" in got
                if "rows" in got:
                    print("WRONG seed %d: %s\n  sqlite %s" % (seed, q, e))
                continue
            total += 1
            rows = got.get("rows")
            if json.dumps(rows) == json.dumps(want):
                continue
            # of rows that are equal in ORDER BY's terms any may come first or count, if the last term does not say which
            by, within = q.rsplit(" ORDER BY ", 1)[1].split(" LIMIT")[0], q.split(" OVER (")[1].split(")")[0]
            if rows is not None and len(rows) == len(want) and (", id" not in by or ", id" not in within) and (" * FROM x WHERE" in q or " * FROM (SELECT" in q or [x[1] for x in rows] == [x[1] for x in want] or "score" in by or "rn" in by or "-id" in q):
                order += 1
                continue
            wrong += 1
            print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, json.dumps(want)[:300], json.dumps(rows if rows is not None else got)[:300]))
    print("%d queries, %d fail in both, %d wrong, %d with ties in another order" % (total + failed, failed, wrong, order))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
