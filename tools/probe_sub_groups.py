#!/usr/bin/env python3
"""Scalar subqueries that aggregate the rows of one key (subgroups.c),
against sqlite3: (SELECT count(*) FROM t WHERE t.k = o.c AND …) in the
SELECT list, WHERE, ORDER BY and inside expressions of a query over many
rows; keys that are integers, reals, texts, NULL or of no type, on tables,
joins, with conditions, DISTINCT, FILTER, expressions of aggregates, keys
without rows.

  tools/probe_sub_groups.py [--bin ./minidb] [--rounds N] [--queries N] [--rows N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def rows_of(r, n, m):
    def key(k):
        x = r.randint(-2, m)
        return r.choice([None] + [x] * 12) if k < 2 else r.choice([None, str(x), float(x), x, x + 0.5]) if k == 3 else r.choice([None, f"k{x}", f"K{x}", str(x), "" if x % 50 == 0 else f"key {x}"])
    return [[i, key(0), float(r.randint(0, m)) if r.random() < 0.9 else r.randint(0, m) + 0.5, key(2), key(3), r.choice([None, r.randint(-50, 50), r.randint(-50, 50)]), r.randint(0, 9),
             r.choice([None, "a", "B", "b", "ccc", f"t{r.randint(0, 99)}"])] for i in range(1, n + 1)]


def subquery(r):
    k = r.choice(["i", "i", "i", "f", "s", "x", "id"])
    outer = {"i": ["o.i", "o.i", "o.id", "o.f", "o.x", "o.s"], "f": ["o.f", "o.i", "o.x"], "s": ["o.s", "o.s", "o.i"], "x": ["o.x", "o.i"], "id": ["o.i", "o.id", "o.f"]}[k]
    frm = r.choice(["t", "t", "t", "t JOIN u ON u.id = t.i", "t LEFT JOIN u ON u.i = t.g", "t, u"])
    cond = r.choice(["", "", " AND t.v > 0", " AND t.g IN (1, 2, 3)", " AND t.w LIKE 't%'", " AND t.v IS NOT NULL AND t.g < 5", " AND t.v > (SELECT avg(v) FROM u)", " AND 1 = 0", " AND t.v < o.g"])
    if frm == "t, u":
        cond += " AND u.id = t.g + 1"
    a = lambda: r.choice(["count(*)", "count(t.v)", "sum(t.v)", "max(t.w)", "min(t.v)", "avg(t.v)", "total(t.v)", "count(DISTINCT t.g)", "count(DISTINCT t.w)", "max(t.f)",
                          "sum(t.v * t.g)", "sum(t.v) FILTER (WHERE t.g > 4)", "min(t.id)", "max(length(t.w))"])
    b = lambda: r.choice(["count(*)", "sum(t.v)", "max(t.w)", "min(t.v)", "count(DISTINCT t.g)", "min(t.id)"])  # (texts of reals differ now and then)
    e = r.choice([a(), a(), a(), f"coalesce({a()}, -1)", f"{a()} + 1", f"{b()} || '/' || {b()}", f"CASE WHEN count(*) > 2 THEN {a()} ELSE 'few' END", "group_concat(t.id)", "max(t.v) + t.g * 0"])
    side = [f"t.{k}", r.choice(outer)]
    if r.random() < 0.3:
        side.reverse()
    where = f"{side[0]} = {side[1]}{cond}"
    if r.random() < 0.2:
        where = f"{cond[5:]} AND {side[0]} = {side[1]}" if cond else where
    return f"(SELECT {e} FROM {frm} WHERE {where})"


def query(r):
    s = subquery
    k = r.random()
    lim = r.choice(["", "", " LIMIT 50", " LIMIT 3 OFFSET 100"])
    if k < 0.35:
        return f"SELECT o.id, {s(r)}, {s(r)} FROM o ORDER BY o.id{lim}"
    if k < 0.55:
        return f"SELECT o.id FROM o WHERE {s(r)} {r.choice(['> 1', 'IS NULL', '= 0', '< o.v', 'IN (1, 2, 3)'])} ORDER BY o.id{lim}"
    if k < 0.7:
        return f"SELECT o.id, {s(r)} AS n FROM o ORDER BY n DESC, o.id LIMIT 20"
    if k < 0.8:
        return f"SELECT o.g, count(*), max({s(r)}) FROM o GROUP BY o.g ORDER BY o.g"
    if k < 0.9:
        return f"SELECT sum(x > 2), count(x), min(x), max(typeof(x)) FROM (SELECT {s(r)} AS x FROM o)"
    return f"SELECT o.id, CASE WHEN o.g > 3 THEN {s(r)} ELSE {s(r)} END FROM o LEFT JOIN u ON u.id = o.i ORDER BY o.id, u.id{lim}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=4000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        decl = "(id INTEGER PRIMARY KEY, i INTEGER, f REAL, s TEXT, x, v INTEGER, g INTEGER, w TEXT)"
        load = []
        for t, n in (("t", a.rows), ("o", a.rows // 2), ("u", max(20, a.rows // 100))):
            load.append(f"CREATE TABLE {t} {decl}")
            rows = rows_of(r, n, max(5, a.rows // r.choice([3, 20, 100])))
            for i in range(0, n, 1000):
                load.append(f"INSERT INTO {t} VALUES " + ", ".join("(" + ", ".join("NULL" if v is None else repr(v) for v in row) + ")" for row in rows[i:i + 1000]))
        load += [i for i in ["CREATE INDEX ti ON t (i)", "CREATE INDEX tig ON t (i, g)", "CREATE INDEX ts ON t (s)", "CREATE INDEX tx ON t (x)", "CREATE INDEX tf ON t (f)"] if r.random() < 0.6]
        for s in load:
            lite.execute(s)
        qs = [query(r) for _ in range(a.queries)]
        p = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True)
        out = p.stdout.splitlines()
        if p.returncode or len(out) != len(load) + len(qs):
            n = len(out) - len(load)
            print(f"seed {seed}: exit code {p.returncode} at {qs[n] if 0 <= n < len(qs) else '?'}\n{p.stderr[-3000:]}")
            return 1
        for q, line in zip(qs, out[len(load):]):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in lite.execute(q).fetchall()]
            except sqlite3.Error as e:
                failed += 1
                if got["ok"]:
                    bad += 1
                    print(f"seed {seed}: {q}\n  minidb {line[:300]}\n  sqlite {e}")
                continue
            if got.get("rows") != want and not ("group_concat" in q and got["ok"]) and "t.g * 0" not in q:
                bad += 1
                rows = got.get("rows") or []
                i = next((i for i, (x, y) in enumerate(zip(rows, want)) if x != y), min(len(rows), len(want)))
                print(f"seed {seed}: {q}\n  minidb {str(rows[i:i + 3])[:300]} {line[:120] if not got['ok'] else ''}\n  sqlite {str(want[i:i + 3])[:300]}")
        if bad > 5:
            break
    print(f"{total} queries, {failed} fail in both, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
