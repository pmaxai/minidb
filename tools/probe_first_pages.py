#!/usr/bin/env python3
"""The first page of a report by partitions (firstparts.c): window functions
over all rows of a table, ORDER BY what they are partitioned by, LIMIT; as it
is, as a subquery or WITH table with and without conditions on its results, with
joins, OFFSET, DESC, NULLS FIRST and LAST, partitions by several terms or not by
the first of ORDER BY, keys that are NULL, of mixed types or of a collation of
their own. The last ORDER BY term is the rowid, so there is one right answer:
that of sqlite3.

    python3 tools/probe_first_pages.py [--bin ./minidb] [--seed 1] [--rounds 8] [--queries 60]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def windows(r, key):
    out = []
    for _ in range(r.choice([1, 1, 1, 2, 3])):
        fn = r.choice(["row_number()", "row_number()", "rank()", "dense_rank()", "sum(v)", "count(*)", "avg(w)", "max(w)", "min(v)", "lag(w)", "lead(w, 1, -1)", "first_value(w)", "last_value(t.id)", "ntile(3)", "total(w)"])
        part = r.choice([key, key, key, key, "%s, h" % key, "h, %s" % key, "h", ""] if r.random() < 0.3 else [key, key, "h, %s" % key])
        by = r.choice(["v, t.id", "w DESC, t.id", "t.id", "t.id DESC", ""] if "(" in fn and fn[:3] in ("sum", "cou", "avg", "max", "min", "tot") else ["v, t.id", "w DESC, t.id", "t.id"])
        frame = r.choice(["", "", "", " ROWS 2 PRECEDING", " ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING", " RANGE BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING"]) if by else ""
        out.append("%s OVER (%s%s%s)" % (fn, "PARTITION BY " + part if part else "", " ORDER BY " + by if by else "", frame))
    return out


def query(r):
    joined = r.random() < 0.25
    key = r.choice(["t.g", "t.g", "t.g", "t.m", "t.s", "t.c", "t.h"] + (["u.k", "u.n", "u.n"] if joined else []))
    wins = windows(r, key)
    some = r.choice(["", "", "", "t.w > 20", "t.v IS NOT NULL", "t.g > 5", "t.h = 3", "t.g IS NOT NULL", "t.id % 50 = 1"])
    item = r.choice(["t JOIN u ON u.k = t.g", "u JOIN t ON t.g = u.k", "t LEFT JOIN u ON u.k = t.g", "t, u"]) if joined else "t"
    conds = [some] if some else []
    if item == "t, u": conds.append("u.k = t.g")
    where = " WHERE " + " AND ".join(conds) if conds else ""
    inner = "SELECT t.id AS id, %s AS k, t.v AS v, %s FROM %s%s" % (key, ", ".join("%s AS x%d" % (w, i) for i, w in enumerate(wins)), item, where)
    way = r.choice(["", "", "", " DESC", " NULLS LAST", " DESC NULLS FIRST"])
    page = " LIMIT %d" % r.choice([1, 5, 20, 50, 400]) + r.choice(["", "", " OFFSET %d" % r.choice([1, 7, 30])])
    if r.random() < 0.35:
        return "%s ORDER BY %s%s, %s%s" % (inner, r.choice(["k", "2", key]), way, r.choice(["id", "t.v, id"]), page)
    outer = r.choice(["", "", "", " WHERE x0 = 1", " WHERE x0 <= 3", " WHERE x0 > 4", " WHERE k > 3", " WHERE v < 50 AND x0 < 9", " WHERE x0 IS NOT NULL"])
    show = r.choice(["*", "*", "id, k, x0", "k, id, x0 + 1 AS y"])
    order = " ORDER BY k%s, %s%s" % (way, r.choice(["id", "x0, id", "v, id"]), page)
    if r.random() < 0.3: return "WITH q AS (%s) SELECT %s FROM q%s%s" % (inner, show, outer, order)
    return "SELECT %s FROM (%s)%s%s" % (show, inner, outer, order)


def same(a, b):
    if isinstance(a, float) and isinstance(b, (int, float)): return abs(a - b) <= 1e-9 * max(1, abs(a), abs(b))
    return a == b


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    total = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n, groups, gaps = r.choice([300, 5000, 9000]), r.choice([4, 60, 700, 3000]), r.choice([0, 0, 0.02])
        null = lambda v: "NULL" if r.random() < gaps else v
        mixed = lambda: r.choice([str(r.randint(0, groups)), "'%d'" % r.randint(0, groups), "%d.5" % r.randint(0, groups), "'x%d'" % r.randint(0, 9), "x'0%d'" % r.randint(0, 9)])
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, g INT, h INT, v INT, w REAL, s TEXT, m, c TEXT COLLATE NOCASE)", "CREATE TABLE u (k INTEGER PRIMARY KEY, n TEXT)",
                "INSERT INTO u VALUES " + ", ".join("(%d, %s)" % (k, null("'n%d'" % (k % 90))) for k in range(0, groups, r.choice([1, 1, 2])))]
        for i in range(0, n, 1000):
            load.append("INSERT INTO t VALUES " + ", ".join("(%d, %s, %d, %s, %.2f, %s, %s, '%s%d')" % (
                k, null(str(r.randint(0, groups))), r.randint(0, 9), null(str(r.randint(0, 99))), r.random() * 50, null("'s%d'" % r.randint(0, groups)), null(mixed()), r.choice("aA"), r.randint(0, groups)) for k in range(i + 1, min(i + 1000, n) + 1)))
        load += [x for x in ["CREATE INDEX tg ON t (g, v)", "CREATE INDEX ts ON t (s)", "CREATE INDEX tm ON t (m)"] if r.random() < 0.3]
        lite = sqlite3.connect(":memory:")
        for s in load: lite.execute(s)
        qs = [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            total += 1
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            try:
                want = [[x.hex() if isinstance(x, bytes) else x for x in row] for row in lite.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            rows = got.get("rows")
            if rows is not None: rows = [[x["blob"] if isinstance(x, dict) else x for x in row] for row in rows]
            if isinstance(want, str) == (rows is None) and (rows is None or (len(rows) == len(want) and all(all(map(same, x, y)) for x, y in zip(rows, want)))): continue
            wrong += 1
            if wrong <= 5: print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, str(want)[:300], str(rows if rows is not None else got)[:300]))
    print("%d queries, %d wrong" % (total, wrong))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
