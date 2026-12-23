#!/usr/bin/env python3
"""Aggregates over joins whose last table is only counted (joincount.c: the
rows an index lookup finds are taken at once) and those that look like it
but are not, against sqlite3: count(*), count(column), DISTINCT, min / max,
sum, HAVING, conditions on the last table, LEFT JOINs, NULL keys, NOT NULL
columns, texts as keys, 2 to 4 tables. Exit 1 on a wrong answer.

usage: tools/probe_join_counts.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r):
    n, m = r.choice([30, 300, 3000]), r.randint(3, 60)
    key = lambda: r.choice(["NULL"] + [str(r.randint(1, m + 3))] * 12)
    odd = lambda: r.choice([key(), key(), "'%d'" % r.randint(1, m), "%d.0" % r.randint(1, m)])
    out = ["CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT, up INT)",
           "CREATE TABLE o (id INTEGER PRIMARY KEY, cust %s, item TEXT, qty INT NOT NULL)" % r.choice(["INT", "INT", "TEXT", ""]),
           "CREATE TABLE t (oid INT, tag TEXT NOT NULL, w INT)"]
    val = odd if r.random() < 0.3 else key
    many = lambda t, k, row: "INSERT INTO %s VALUES %s" % (t, ", ".join(row(i) for i in range(1, k + 1)))
    out.append(many("c", m, lambda k: "(%d, 'n%d', 'city%d', %s)" % (k, r.randint(1, 9), r.randint(1, 4), key())))
    out.append(many("o", n, lambda k: "(%d, %s, 'i%d', %d)" % (k, val(), r.randint(1, 9), r.randint(0, 5))))
    out.append(many("t", n, lambda k: "(%d, 't%d', %s)" % (r.randint(1, n + 5), r.randint(1, 6), key())))
    for t, cols in (("o", "cust"), ("o", "cust, qty"), ("o", "item"), ("t", "oid"), ("t", "w"), ("c", "up"), ("c", "city")):
        if r.random() < 0.6:
            out.append("CREATE INDEX %s_%s ON %s (%s)" % (t, cols.replace(", ", "_"), t, cols))
    return out


def query(r):
    j = lambda: r.choice(["JOIN", "LEFT JOIN"])
    frm, ts = r.choice([("c %s o ON o.cust = c.id" % j(), "co"), ("o %s t ON t.oid = o.id" % j(), "ot"), ("o JOIN c ON c.id = o.cust", "co"),
                        ("c %s o ON o.cust = c.id %s t ON t.oid = o.id" % (j(), j()), "cot"), ("c %s c d ON d.up = c.id" % j(), "cd"),
                        ("c %s o ON o.cust = c.id AND o.qty > 1" % j(), "co"), ("c %s t ON t.w = c.id %s o ON o.cust = c.id" % (j(), j()), "cto"),
                        ("c JOIN o ON o.cust = c.id JOIN c d ON d.up = c.id", "cod")])
    cols = {"c": ["id", "name", "city", "up"], "d": ["id", "name", "city", "up"], "o": ["id", "cust", "item", "qty"], "t": ["rowid", "oid", "tag", "w"]}
    col = lambda: (lambda t: "%s.%s" % (t, r.choice(cols[t])))(r.choice(ts))
    calls = [r.choice(["count(*)", "count(*)", "count(%s)", "count(%s)", "count(DISTINCT %s)", "min(%s)", "max(%s)", "sum(DISTINCT %s)", "total(%s)",
                       "count(*) + 1", "count(%s) FILTER (WHERE c.id > 2)" if "c" in ts else "count(*)", "count(%s || 'x')"]) for _ in range(r.randint(1, 3))]
    calls = [x % col() if "%s" in x else x for x in calls]
    w = [r.choice([col() + " IS NOT NULL", col() + " > 2", col() + " IN (1, 2, 3)", col() + " = 3", "(SELECT count(*) FROM t z WHERE z.w = %s) < 9" % col(),
                   col() + " <> 'n3'"]) for _ in range(r.choice([0, 0, 1]))]
    key = r.choice([None, ts[0] + "." + cols[ts[0]][0], ts[0] + "." + cols[ts[0]][0], col()])
    tail = " WHERE " + " AND ".join(w) if w else ""
    if not key:
        return "SELECT %s FROM %s%s" % (", ".join(calls), frm, tail)
    having = r.choice(["", "", " HAVING count(*) > 1", " HAVING count(%s) < 5" % col()])
    return "SELECT %s, %s FROM %s%s GROUP BY %s%s ORDER BY %s" % (key, ", ".join(calls), frm, tail, key, having, key)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=150)
    ap.add_argument("--queries", type=int, default=40)
    a = ap.parse_args()
    total = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start = setup(r)
        qs = [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(start + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in start:
            db.execute(s)
        for q, line in zip(qs, out):
            total += 1
            want = [list(x) for x in db.execute(q)]
            got = json.loads(line).get("rows")
            if got != want:
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, str(want)[:300], line[:300]))
    print("%d queries, %d wrong" % (total, wrong))
    sys.exit(1 if wrong or total < a.rounds * a.queries else 0)


if __name__ == "__main__":
    main()
