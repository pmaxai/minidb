#!/usr/bin/env python3
"""Queries that read no more than the first two columns of an index stored
in the file (cold_cover.c), each in a process of its own: groups, counts,
sums, sets of EXISTS and IN, keys looked up; columns with every kind of value (large
integers, reals, long texts, NULL, blobs), of every affinity; some rows
changed, deleted or added since the index was stored. Also pages by
(a, b) < (x, y) and its forms with OR (ix_or_bounds). Against sqlite3.
Usage: tools/probe_cold_cover.py [--bin ./minidb] [--seed S] [--rounds N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=random.randrange(1 << 30))
ap.add_argument("--rounds", type=int, default=5)
ap.add_argument("--rows", type=int, default=6000)
args = ap.parse_args()
tmp = tempfile.mkdtemp()
path = os.path.join(tmp, "p.db")
checked = 0


def run(sql):
    p = subprocess.run([args.bin, "--json", path], input=sql + ";\n", capture_output=True, text=True)
    lines = p.stdout.splitlines()
    if p.returncode or not lines:
        sys.exit(f"{where}: minidb ended with {p.returncode}: {sql[:300]}\n{p.stderr[-600:]}")
    return json.loads(lines[-1])


def norm(v):
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    return v


def equal(a, b):
    if len(a) != len(b):
        return False
    for x, y in zip(a, b):
        for u, v in zip(x, y):
            if u != v and not (isinstance(u, (int, float)) and isinstance(v, (int, float)) and abs(u - v) <= 1e-9 * max(1, abs(u), abs(v))):
                return False
    return True


def both(db, sql, order=True):
    global checked
    mine = run(sql)
    try:
        want = [[norm(v) for v in r] for r in db.execute(sql).fetchall()]
    except sqlite3.Error as e:
        want = e
    if isinstance(want, sqlite3.Error) or not mine["ok"]:
        if isinstance(want, sqlite3.Error) != (not mine["ok"]):
            sys.exit(f"{where}: {sql}\n  minidb {str(mine)[:300]}\n  sqlite {want}")
        return
    if "rows" not in mine:
        return
    checked += 1
    got = mine["rows"]
    if not order:
        # (which of 2 and 2.0 stands for both in a DISTINCT, is the first one's, and the rows come by an index)
        key = lambda r: json.dumps([float(v) if isinstance(v, int) and abs(v) < 1 << 53 else v for v in r], sort_keys=True)
        got, want = sorted(got, key=key), sorted(want, key=key)
    if not equal(got, want):
        sys.exit(f"{where}: {sql}\n  minidb {str(got)[:400]}\n  sqlite {str(want)[:400]}")


for rnd in range(args.rounds):
    r = random.Random(args.seed * 1000 + rnd)
    where = f"seed {args.seed} round {rnd}"
    for f in os.listdir(tmp):
        os.remove(os.path.join(tmp, f))
    db = sqlite3.connect(":memory:", isolation_level=None)
    n = args.rows
    types = [r.choice(["INTEGER", "INTEGER", "INT", "REAL", "TEXT", "NUMERIC", "", "TEXT"]) for _ in range(3)]
    kinds = [r.choice(["key", "key", "key", "big", "real", "mixed", "short", "long"]) for _ in range(3)]

    def value(k):
        kind = kinds[k]
        if r.random() < 0.04:
            return "NULL"
        if kind == "big":
            return str(r.choice([r.randint(-5, 50), r.randint(-5, 50), (1 << 50) + r.randint(0, 3), (1 << 53) + r.randint(0, 3)]))
        if kind == "real":
            return r.choice([str(r.randint(0, 40)), "%.2f" % r.uniform(0, 9), "2.5", "7.000000000000001"])
        if kind == "mixed":
            return r.choice([str(r.randint(0, 40)), "'x%d'" % r.randint(0, 9), "x'0102'", "''"])
        if kind == "short":
            return r.choice(["'open'", "'done'", "'doing'", "''", "'%d'" % r.randint(0, 9), "'1234567'"])
        if kind == "long":
            return "'long text %d'" % r.randint(0, 30)
        return str(r.randint(-3, r.choice([5, 60, 3000])))

    def rows(lo, hi):
        return ", ".join(f"({i}, {value(0)}, {value(1)}, {value(2)}, 'pad {i}')" for i in range(lo, hi))

    setup = [f"CREATE TABLE t(id INTEGER PRIMARY KEY, a {types[0]}, b {types[1]}, c {types[2]}, d TEXT)",
             "CREATE TABLE u(id INTEGER PRIMARY KEY, k INT)",
             "INSERT INTO u WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 400) SELECT v, v % 70 FROM g",
             "CREATE TABLE w(ref INT, part INT)",
             f"INSERT INTO w WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < {n}) SELECT v * {r.choice([1, 2, 3])}, v % 5 FROM g"]
    ix = r.sample(["CREATE INDEX i1 ON t(a)", "CREATE INDEX i2 ON t(a, b)", "CREATE INDEX i3 ON t(b, a, c)", "CREATE INDEX i4 ON t(c)",
                   "CREATE INDEX i5 ON t(c, b)", "CREATE INDEX i6 ON t(b)", "CREATE INDEX i7 ON t(b, id)"], r.randint(1, 4))
    for lo in range(1, n, 1000):
        setup.append("INSERT INTO t VALUES " + rows(lo, min(lo + 1000, n)))
    setup += ix  # (made with the rows there: stored at the end of the process)
    subprocess.run([args.bin, "--json", path], input=";\n".join(setup) + ";\n", capture_output=True, text=True)
    for s in setup:
        db.execute(s)
    top = n
    for step in range(8):
        if step and r.random() < 0.6:
            i = r.randint(1, top)
            for s in r.sample([f"DELETE FROM t WHERE id = {i}", f"DELETE FROM t WHERE id BETWEEN {i} AND {i + r.randint(1, 200)}",
                               f"UPDATE t SET {r.choice('abc')} = {value(0)} WHERE id = {i}", f"INSERT INTO t VALUES {rows(top + 1, top + 4)}",
                               f"INSERT OR REPLACE INTO t VALUES {rows(i, i + 1)}"], r.randint(1, 2)):
                both(db, s)
                top += 5 if "INSERT INTO" in s else 0
        x, y = r.sample("abc", 2)
        for _ in range(4):
            g = r.choice([x, x, f"{x}, {y}", f"{x}, {y}", f"typeof({x})"])
            aggs = r.sample(["count(*)", f"count({x})", f"count({y})", f"count(DISTINCT {y})", f"min({y})", f"max({y})", f"sum({y})", f"avg({y})",
                             f"total({y})", "min(id)", "sum(id)"], r.randint(1, 3))
            w = r.choice(["", "", f" WHERE {x} > 5", f" WHERE {y} IS NOT NULL", f" WHERE {x} = {y}", " WHERE id % 3 = 1"])
            v, v2 = value("abc".index(x)), value("abc".index(y))
            find = r.choice([f"{x} = {v}", f"{x} = {v}", f"{x} IS {v}", f"{x} IN ({v}, {v2}, 3)", f"{x} BETWEEN {v} AND {v2}", f"{x} = {v} AND {y} = {v2}", f"{x} = {v} AND {y} > {v2}", f"{x} > {v} AND id < 900"])
            for sel in r.sample(["id", x, f"id, {x}", f"{y}, {x}", f"typeof({x}), {x}", "count(*)", f"max({y})", f"group_concat({x}, '|' ORDER BY id)", f"rowid, {x}, {y}"], 2):
                both(db, f"SELECT {sel} FROM t WHERE {find}{'' if '(' in sel and 'typeof' not in sel else r.choice(['', ' ORDER BY id DESC', ' ORDER BY id LIMIT 3'])}", "ORDER" in sel)
            if r.random() < 0.5:
                both(db, f"SELECT u.id, {r.choice(['count(*)', 'count(t.id)', f'max(t.{x})', f'min(t.{y})'])} FROM u {r.choice(['', 'LEFT '])}JOIN t ON t.{x} = u.k WHERE u.id {r.choice([f'= {r.randint(1, 400)}', '< 9', f'IN ({r.randint(1, 400)}, {r.randint(1, 400)})'])} GROUP BY u.id ORDER BY u.id")
            if r.random() < 0.4:  # (passes that need no order, and what a subquery reads of the row)
                test = r.choice([f"EXISTS (SELECT 1 FROM u WHERE u.id = t.{x})", f"NOT EXISTS (SELECT 1 FROM u WHERE u.k = t.{x} AND u.id < 200)", f"(SELECT k FROM u WHERE u.id = t.{x}) > {r.randint(0, 60)}",
                                 f"{x} IN (SELECT id FROM u WHERE k < 40)", f"{x} NOT IN (SELECT id FROM u WHERE k < 40)", f"EXISTS (SELECT 1 FROM u WHERE u.id = t.{x} AND u.k > t.{y})", f"{x} > 5"])
                both(db, f"SELECT {r.choice(['id', 'count(*)', y, f'DISTINCT {y}', f'id, {x}', f'(SELECT max(k) FROM u WHERE u.id = t.{y}), id'])} FROM t WHERE {test}", False)
                both(db, f"SELECT DISTINCT {g} FROM t{w}", False)
            if r.random() < 0.3:  # (many rows looked up by their ids)
                both(db, f"SELECT {r.choice([f'count(t.{x})', f'sum(t.{x}), count(*)', f'w.part, max(t.{x}), min(t.{y})', f't.{x}, w.ref'])} FROM w {r.choice(['', '', 'LEFT '])}JOIN t ON t.id = w.ref "
                         f"WHERE w.part {r.choice(['< 3', '<> 1', '= 2', '>= 0'])}{r.choice([' GROUP BY w.part', ''])}".replace("w.part, max", "min(w.part), max"), False)
                both(db, f"SELECT count(*) FROM t LEFT JOIN u ON u.id = t.{x} WHERE u.id IS NULL")
            k = r.random()
            if k < 0.4:
                both(db, f"SELECT {g}, {', '.join(aggs)} FROM t{w} GROUP BY {g} ORDER BY {g}{r.choice(['', ' LIMIT 4', ' LIMIT 2 OFFSET 3'])}")
            elif k < 0.5:
                both(db, f"SELECT {', '.join(aggs)} FROM t{w}")
            elif k < 0.6:
                both(db, f"SELECT DISTINCT {g} FROM t{w} ORDER BY {g} LIMIT 20")
            elif k < 0.7:
                both(db, f"SELECT id FROM u WHERE {r.choice(['', 'NOT '])}EXISTS (SELECT 1 FROM t WHERE t.{x} = u.k) ORDER BY id LIMIT {r.choice([5, 1000])}")
            elif k < 0.8:
                both(db, f"SELECT id FROM u WHERE k {r.choice(['', 'NOT '])}IN (SELECT {x} FROM t{r.choice(['', w])}) ORDER BY id LIMIT {r.choice([5, 1000])}")
            else:
                up = r.random() < 0.5
                o, dr, vx, vy = "<>"[up], "" if up else " DESC", value("abc".index(x)), value("abc".index(y))
                cond = r.choice([f"({x}, {y}) {o} ({vx}, {vy})", f"{x} {o} {vx} OR ({x} = {vx} AND {y} {o} {vy})",
                                 f"{x} {o} {vx} OR ({x} = {vx} AND id {o} {r.randint(1, top)})", f"({x}, id) {o} ({vx}, {r.randint(1, top)})"])
                both(db, f"SELECT id, {x} FROM t WHERE {cond} ORDER BY {x}{dr}, {y}{dr}, id{dr} LIMIT {r.choice([3, 20])}")
print(f"seed {args.seed}: {checked} answers, 0 differ")
