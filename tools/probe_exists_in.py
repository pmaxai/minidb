#!/usr/bin/env python3
"""EXISTS (SELECT … WHERE inner = outer AND …) that is run as IN
(existsin.c) and joins that are searched from the side of a narrow condition
(select.c join_first), against sqlite3: a large table (5,000 rows) with
values of all kinds and affinities, one or two tables in the subquery, with
and without indexes; other conditions, joins outside, NOT EXISTS beside it,
ORDER BY … LIMIT, counts, groups, subqueries in the result, UPDATE and DELETE.

    python3 tools/probe_exists_in.py [--bin ./minidb] [--seed 1] [--rounds 10] [--queries 60] [--rows 5000]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def subquery(r, out):
    """One that looks for the row `out` (t or, joined, d) of the query around it."""
    x = r.choice([out + ".k", out + ".k", out + ".id", out + ".v", out + ".s"])
    a = r.choice(["a.x", "a.x", "a.x", "a.id", "a.v", "a.s"])
    link = "%s = %s" % ((a, x) if r.random() < 0.7 else (x, a))
    own = r.choice(["a.u = %d" % r.randint(1, 30), "a.u = %d" % r.randint(1, 30), "a.u IN (%d, %d)" % (r.randint(1, 30), r.randint(1, 30)), "a.s = 's3'", "a.v > 5", "a.id < 40", "a.id = %d" % r.randint(1, 90),
                    "a.s LIKE 's1%'", "a.u IS NOT NULL", "abs(a.u) < 9"])
    terms = [link, own] + ([r.choice(["a.v <> 3", "a.v IS NOT NULL", "a.x < 300", "a.s <> 's2'"])] if r.random() < 0.3 else [])
    r.shuffle(terms)
    frm = "a"
    if r.random() < 0.3:
        frm, terms = r.choice([("a JOIN b ON b.aid = a.id", terms + [r.choice(["b.w = 2", "b.w < 4", "b.aid > 3"])]), ("b, a", terms + ["b.aid = a.id", "b.w = %d" % r.randint(0, 5)]), ("a JOIN b USING (id)", terms)])
    show = r.choice(["1", "*", "a.id", "NULL", "a.x + 1"])
    tail = r.choice(["", "", "", " LIMIT 1", " ORDER BY a.v"])
    return "EXISTS (SELECT %s FROM %s WHERE %s%s)" % (show, frm, " AND ".join(terms), tail)


def query(r):
    out = r.choice(["t", "t", "t", "d"])
    frm = "t" if out == "t" and r.random() < 0.6 else r.choice(["t JOIN d ON d.id = t.k", "d JOIN t ON t.k = d.id", "t LEFT JOIN d ON d.id = t.k"])
    has = subquery(r, out)
    w = [has]
    if r.random() < 0.5:
        w.append(r.choice(["t.v > 4", "t.s = 's1'", "t.id < 900", "t.k = %d" % r.randint(1, 400), "t.id = %d" % r.randint(1, 5000), "NOT " + subquery(r, "t"), subquery(r, "t"), "(t.v = 1 OR %s)" % subquery(r, "t"), "t.v IS NULL"]))
    if " d " in frm + " " and r.random() < 0.5:
        w.append(r.choice(["d.g = 3", "d.g < 5", "d.id < 50"]))
    r.shuffle(w)
    where = " WHERE " + " AND ".join(w)
    k = r.random()
    if k < 0.3:
        return "SELECT count(*), sum(t.id), min(t.v) FROM %s%s" % (frm, where)
    if k < 0.45:
        return "SELECT t.v, count(*) FROM %s%s GROUP BY t.v ORDER BY 1" % (frm, where)
    if k < 0.55:
        return "SELECT t.id, %s FROM t WHERE t.id < 60 AND %s ORDER BY t.id" % (subquery(r, "t"), subquery(r, "t"))
    if k < 0.6:
        return "UPDATE t SET v = coalesce(v, 0) + 1%s" % " WHERE " + subquery(r, "t")
    if k < 0.63:
        return "DELETE FROM t WHERE id % 50 = 7 AND " + subquery(r, "t")
    if k < 0.7:
        return "SELECT g, (SELECT count(*) FROM t WHERE t.k = d.id AND %s) FROM d ORDER BY id LIMIT 20" % subquery(r, "t")
    return "SELECT t.id, t.v FROM %s%s ORDER BY %s%s" % (frm, where, r.choice(["t.id", "t.v, t.id", "t.v DESC, t.id", "abs(t.v - 5), t.id"]), r.choice(["", " LIMIT 10", " LIMIT 5 OFFSET 3"]))


def setup(r, n):
    kind = lambda: r.choice(["INT", "INT", "INTEGER", "TEXT", "", "REAL", "NUMERIC"])
    odd = r.choice([0, 0, 0.05])
    val = lambda m: ("NULL" if r.random() < 0.3 else r.choice(["'%d'", "%d.0", "'x%d'", "%d.5"]) % r.randint(1, m)) if r.random() < odd else str(r.randint(1, m))
    load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k %s, v INT, s TEXT%s)" % (kind(), r.choice(["", "", " COLLATE NOCASE"])), "CREATE TABLE d (id INTEGER PRIMARY KEY, g INT, k INT, v INT, s TEXT)",
            "CREATE TABLE a (id INTEGER PRIMARY KEY, x %s, u INT, v INT, s TEXT)" % kind(), "CREATE TABLE b (id INTEGER PRIMARY KEY, aid INT, w INT)"]
    rows = {"t": (n, lambda i: "(%d,%s,%s,'%s%d')" % (i, val(400), val(12), r.choice("sssS"), r.randint(0, 9))), "d": (400, lambda i: "(%d,%d,%d,%d,'s%d')" % (i, r.randint(0, 9), r.randint(1, 400), r.randint(0, 9), r.randint(0, 9))),
            "a": (r.choice([50, 900, 6000]), lambda i: "(%d,%s,%s,%s,'s%d')" % (i, val(400), val(30), val(12), r.randint(0, 9))), "b": (700, lambda i: "(%d,%d,%d)" % (i, r.randint(1, 900), r.randint(0, 5)))}
    for t, (m, row) in rows.items():
        for i in range(0, m, 1000):
            load.append("INSERT INTO %s VALUES %s" % (t, ",".join(row(j) for j in range(i + 1, min(i + 1000, m) + 1))))
    return load + ["CREATE INDEX " + x for x in ["t_k ON t (k)", "t_v ON t (v)", "a_u ON a (u)", "a_xu ON a (x, u)", "b_a ON b (aid)", "a_s ON a (s)"] if r.random() < 0.5]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=5000)
    a = ap.parse_args()
    total = wrong = left = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = setup(r, a.rows)
        qs = [query(r) for _ in range(a.queries)]
        lite = sqlite3.connect(":memory:", isolation_level=None)
        for s in load:
            lite.execute(s)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            steps = [0]

            def late():
                steps[0] += 1
                return steps[0] > 300 and q.startswith("SELECT")

            lite.set_progress_handler(late, 1000000)
            try:
                want = [list(x) for x in lite.execute(q)]
            except sqlite3.OperationalError as e:
                if "interrupted" not in str(e):
                    raise
                left += 1
                continue
            total += 1
            if json.dumps(got.get("rows", [] if got.get("ok") else None)) != json.dumps(want):
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s\n  %s" % (seed, q, json.dumps(want)[:300], json.dumps(got.get("rows", got))[:300], [x for x in load if "INSERT" not in x]))
    print("%d queries (%d too slow for sqlite3), %d wrong" % (total, left, wrong))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
