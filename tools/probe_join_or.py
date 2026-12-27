#!/usr/bin/env python3
"""Joins with ORs, IN lists and constants against sqlite3: the rows and
their order, for small tables with random indexes.

What it varies: two or three tables; ON with an equality, an OR of
equalities (also with an AND inside), a list with columns (u.id IN (t.a,
t.b)), or both; WHERE with constants on the columns joined by, ORs of
them, lists, ORs whose sides read other tables too; LEFT JOINs; ORDER BY, LIMIT, GROUP BY, aggregates,
EXISTS and other subqueries. Values are integers or texts.

    python3 tools/probe_join_or.py [--bin ./minidb] [--seed 1] [--rounds 40] [--show 3]
"""
import argparse
import collections
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLES = {"t": "id INTEGER PRIMARY KEY, a INT, b INT, c TEXT, u INT", "u": "id INTEGER PRIMARY KEY, x INT, y INT, z TEXT",
          "v": "id INTEGER PRIMARY KEY, p INT, q INT, r TEXT"}
INDEXES = ["ta ON t (a)", "tb ON t (b)", "tu ON t (u)", "tcb ON t (c, b)", "ux ON u (x)", "uy ON u (y)", "uz ON u (z, x)", "vp ON v (p)", "vqr ON v (q, r)", "vr ON v (r)"]
PAIRS = {"tu": ["u.id = t.u", "u.x = t.a", "u.y = t.b", "u.z = t.c", "t.a = u.x", "t.b = u.y", "t.u = u.id", "u.y = t.a", "u.y = t.b + 1"],
         "uv": ["v.p = u.x", "v.q = u.y", "v.r = u.z", "u.x = v.p", "u.id = v.q", "v.id = u.y"],
         "tv": ["v.p = t.a", "v.q = t.b", "v.r = t.c", "t.u = v.id", "t.a = v.p"]}
LISTS = {"tu": ["u.id IN (t.a, t.u)", "u.x IN (t.a, t.b)", "t.b IN (u.x, u.y)", "u.y IN (t.a, t.b, 7)", "u.z IN (t.c, 'c1')"],
         "uv": ["v.p IN (u.x, u.y)", "u.id IN (v.p, v.q)"], "tv": ["v.q IN (t.a, t.b)", "t.a IN (v.p, v.q)"]}


def value(r, col, n):
    c = col[2:]
    return "'c%d'" % r.randint(0, 12) if c in "czr" else str(r.randint(1, n) if c in ("id", "u") else r.randint(0, 9) if c in "axp" else r.randint(0, 30))


def alone(r, t, n):
    col = r.choice({"t": ["t.a", "t.b", "t.b", "t.c", "t.id", "t.u"], "u": ["u.x", "u.y", "u.y", "u.z", "u.id"], "v": ["v.p", "v.q", "v.r", "v.id"]}[t])
    k = r.random()
    if k < 0.6:
        return "%s = %s" % (col, value(r, col, n))
    if k < 0.75:
        return "%s IN (%s)" % (col, ", ".join(value(r, col, n) for _ in range(r.randint(1, 4))))
    return "%s %s %s" % (col, r.choice(["<", ">", ">="]), value(r, col, n))


def cond(r, pair, n):
    """A condition that joins the two tables of pair."""
    k = r.random()
    one = lambda: r.choice(PAIRS[pair])
    if k < 0.35:
        return one()
    if k < 0.55:
        return "(%s OR %s)" % (one(), one())
    if k < 0.65:
        return "((%s AND %s) OR %s)" % (one(), alone(r, r.choice(pair), n), one())
    if k < 0.75:
        return r.choice(LISTS[pair])
    if k < 0.85:
        return "%s AND (%s OR %s)" % (one(), alone(r, r.choice(pair), n), alone(r, r.choice(pair), n))
    if k < 0.92:
        return "(%s OR %s)" % (one(), alone(r, r.choice(pair), n))
    return "%s AND %s" % (one(), alone(r, r.choice(pair), n))


def query(r, n):
    three = r.random() < 0.35
    ts = ["t", "u"] + ["v"] * three
    if r.random() < 0.3:
        ts.reverse()
    sql = ts[0]
    for i in range(1, len(ts)):
        other = r.choice(ts[:i])
        pair = "".join(sorted(ts[i] + other))
        sql += " %s %s ON %s" % (r.choice(["JOIN", "JOIN", "JOIN", "JOIN", "JOIN", "CROSS JOIN", "LEFT JOIN", "LEFT JOIN"]), ts[i], cond(r, pair, n))
    where = []
    if r.random() < 0.6:
        t = r.choice(ts)
        where.append(alone(r, t, n) if r.random() < 0.6 else "(%s OR %s)" % (alone(r, t, n), alone(r, t if r.random() < 0.7 else r.choice(ts), n)))
    if three and r.random() < 0.3:  # sides that also read other tables, which may come later in the join
        t = r.choice(ts)
        part = lambda: alone(r, r.choice(ts), n) if r.random() < 0.5 else r.choice(PAIRS[r.choice(["tu", "uv", "tv"])])
        where.append("(%s)" % " OR ".join("(%s)" % " AND ".join(r.sample([alone(r, t, n), part()], 2)) for _ in range(r.randint(2, 3))))
    if r.random() < 0.15:
        t = r.choice([x for x in ts if x != "v"])
        pair = "tv" if t == "t" else "uv"
        if not three:
            where.append(r.choice(["EXISTS (SELECT 1 FROM v WHERE %s)", "NOT EXISTS (SELECT 1 FROM v WHERE %s)", "(SELECT count(*) FROM v WHERE %s) > 1",
                                   "(SELECT max(v.q) FROM v WHERE %s) > 20"]) % cond(r, pair, n))
    ids = ", ".join(t + ".id" for t in ts)
    k = r.random()
    tail = ""
    if k < 0.1:
        ids = "count(*), sum(%s.id), min(%s.id)" % (ts[0], ts[-1])
    elif k < 0.2:
        col = r.choice(["t.a", "u.x", "t.c"])
        ids, tail = "%s, count(*)" % col, " GROUP BY " + col
    elif k < 0.35:
        tail = " ORDER BY " + r.choice(["t.a", "u.y", "t.b DESC", "u.id DESC", "t.c, u.x", "t.b NULLS LAST", "u.y DESC NULLS FIRST", "u.x NULLS FIRST, t.b DESC NULLS LAST"])
        if r.random() < 0.3:
            tail += " LIMIT %d" % r.randint(1, 20)
    elif k < 0.45:
        tail = " LIMIT %d" % r.randint(1, 9)
    elif k < 0.5:
        ids = "group_concat(t.id || '.' || u.id)"
    return "SELECT %s FROM %s%s%s" % (ids, sql, " WHERE " + " AND ".join(where) if where else "", tail)


def setup(r):
    n = r.choice([20, 60, 200])
    m = {t: r.choice([n, n, max(5, n // 5)]) for t in TABLES}
    nulls = r.choice([0, 0, 0.05])
    some = lambda v: "NULL" if r.random() < nulls else str(v)
    rows = {"t": lambda i: "(%d, %s, %s, 'c%d', %d)" % (i, some(r.randint(0, 9)), some(r.randint(0, 30)), r.randint(0, 12), r.randint(1, n)),
            "u": lambda i: "(%d, %s, %s, 'c%d')" % (i, some(r.randint(0, 9)), some(r.randint(0, 30)), r.randint(0, 12))}
    rows["v"] = rows["u"]
    load = ["CREATE TABLE %s (%s)" % x for x in TABLES.items()]
    load += ["INSERT INTO %s VALUES %s" % (t, ", ".join(rows[t](i) for i in range(1, m[t] + 1))) for t in TABLES]
    return n, load + ["CREATE INDEX " + x for x in INDEXES if r.random() < 0.5]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=40)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--show", type=int, default=3)
    a = ap.parse_args()
    count, wrong, shown = collections.Counter(), 0, 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n, load = setup(r)
        qs = [query(r, n) for _ in range(a.queries)]
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            want = [list(x) for x in lite.execute(q)]
            plan = [x[3] for x in lite.execute("EXPLAIN QUERY PLAN " + q)]
            kind = "by several indexes" if any("MULTI" in x for x in plan) else "otherwise"
            rows = got.get("rows")
            same = rows == want
            if "EXISTS" in q and rows is not None and sorted(map(json.dumps, rows)) == sorted(map(json.dumps, want)):
                same = True  # (as a join since sqlite3 3.51: another order)
            count[kind, same] += 1
            if same:
                continue
            bad = rows is None or (" LIMIT" not in q and "concat" not in q and sorted(map(json.dumps, rows)) != sorted(map(json.dumps, want)))
            wrong += bad
            if bad or shown < a.show:
                shown += not bad
                print("%s seed %d: %s\n  %s\n  sqlite %s\n  minidb %s" % ("WRONG" if bad else "ORDER", seed, q, plan, str(want)[:200], str(rows if rows is not None else got)[:200]))
    total = sum(count.values())
    other = sum(v for (k, same), v in count.items() if not same)
    print("%d joins (%d by several indexes in sqlite3), %d wrong, %d in another order" % (total, sum(v for (k, s), v in count.items() if k[0] == "b"), wrong, other - wrong))
    sys.exit(1 if wrong or other > total // 80 + 3 else 0)


if __name__ == "__main__":
    main()
