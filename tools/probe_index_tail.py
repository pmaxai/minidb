#!/usr/bin/env python3
"""Column indexes of tables over 4096 rows stay in use while their rows
change (colidx_follow.c: rows appended, changed and deleted are noted, looked
at one by one by the next lookups, then put into the arrays in one pass):
INSERTs, REPLACEs, upserts, UPDATEs of indexed and other columns and DELETEs
between lookups by indexed columns: equality, IN lists, joins, ranges, ORDER
BY … LIMIT, one and two column indexes, NULLs, reals equal to integers, texts
that differ after more than 7 bytes. Larger changes drop the index. Every answer is
compared with SQLite's, in order where the query has ORDER BY.

  tools/probe_index_tail.py [--bin ./minidb] [--seed N] [--rounds N] [--steps N] [--rows N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def value(r):
    k = r.random()
    if k < 0.06:
        return "NULL"
    if k < 0.12:
        return f"{r.randint(0, 40)}.0"
    if k < 0.18:
        return f"'{r.choice(['x', 'y', 'Z', 'w'])}{r.randint(0, 9)}'"
    if k < 0.22:
        return f"{r.randint(0, 40)}.5"
    return str(r.randint(0, 40))


def text(r):
    return f"'{r.choice(['p', 'q', 'r', 'common prefix ', 'common prefix ', 'common '])}{r.randint(0, 30)}'"


def lookup(r):
    v = value(r)
    lo, hi = sorted((r.randint(-1, 41), r.randint(-1, 41)))
    if r.random() < 0.5:
        d = r.choice(["", " DESC"])
        return r.choice([
            f"SELECT id, a FROM t ORDER BY a{d}, id LIMIT {r.randint(1, 9)}",
            f"SELECT id, b, c FROM t ORDER BY b{d}, c{d}, id{d} LIMIT {r.randint(1, 9)}",
            f"SELECT id, d FROM t WHERE d > {text(r)} ORDER BY d, id LIMIT {r.randint(1, 30)}",
            f"SELECT id, d FROM t WHERE d BETWEEN {text(r)} AND {text(r)} ORDER BY d{d}, id",
            f"SELECT id, a FROM t WHERE a > {lo} AND a <= {hi} ORDER BY a, id",
            f"SELECT id, a FROM t WHERE a > {lo} AND a < {lo + 2}",
            f"SELECT count(*), sum(id) FROM t WHERE a >= {lo} AND a < {hi}",
            f"SELECT count(*), min(id), max(id) FROM t WHERE d < {text(r)}",
            f"SELECT id FROM t WHERE b >= {v} AND b <= {hi} ORDER BY b, c, id LIMIT 20",
            f"SELECT id, a FROM t WHERE a = {v} AND id > {r.randint(1, 5000)}",
            f"SELECT min(a), max(a), min(d), max(d), max(b) FROM t",
            f"SELECT s.x, count(*), sum(t.id) FROM s JOIN t ON t.a BETWEEN s.x AND s.x + 1 GROUP BY s.x ORDER BY s.x",
            f"SELECT a, count(*) FROM t WHERE a < {lo} GROUP BY a ORDER BY a",
            f"SELECT DISTINCT d FROM t ORDER BY d{d} LIMIT 5",
            f"SELECT count(*) FROM t WHERE d IN ({text(r)}, {text(r)})",
        ])
    return r.choice([
        f"SELECT id, a, b, c FROM t WHERE a = {v} ORDER BY id",
        f"SELECT id FROM t WHERE a = {v}",
        f"SELECT count(*), sum(id) FROM t WHERE a = {v}",
        f"SELECT id, c FROM t WHERE b = {v} ORDER BY c, id",
        f"SELECT id, b, c FROM t WHERE b = {v} AND c > {r.randint(0, 40)}",
        f"SELECT id FROM t WHERE a IN ({v}, {value(r)}, {value(r)}) ORDER BY id",
        f"SELECT s.x, t.id FROM s JOIN t ON t.a = s.x ORDER BY s.x, t.id",
        f"SELECT s.x, count(t.id) FROM s LEFT JOIN t ON t.b = s.x GROUP BY s.x ORDER BY s.x",
        f"SELECT id, d, e FROM t WHERE d = {text(r)} ORDER BY id",
        f"SELECT id, e FROM t WHERE a = {v} AND e IS NOT NULL ORDER BY id",
    ])


def change(r, n):
    k = r.random()
    row = f"{value(r)}, {value(r)}, {value(r)}, {text(r)}"
    i = r.randint(1, n)
    if k < 0.4:
        return f"INSERT INTO t (a, b, c, d) VALUES ({row})"
    if k < 0.43:
        return f"INSERT OR IGNORE INTO t (id, a, b, c, d) VALUES ({i}, {row})"
    if k < 0.5:
        return f"INSERT OR REPLACE INTO t (id, a, b, c, d) VALUES ({i}, {row}), ({r.randint(1, n)}, {row})"
    if k < 0.53:
        return f"INSERT INTO t (id, a, b, c, d) VALUES ({i}, {row}) ON CONFLICT (id) DO UPDATE SET a = excluded.a, d = {text(r)}"
    if k < 0.56:
        return f"REPLACE INTO t (id, a, b, c, d) SELECT id + {r.randint(0, 2)}, b, a, c, d FROM t WHERE id BETWEEN {i} AND {i + r.randint(0, 9)}"
    if k < 0.76:
        col = r.choice(["a", "a", "b", "c", "d", "d", "e"])
        v = text(r) if col == "d" else value(r)
        return r.choice([f"UPDATE t SET {col} = {v} WHERE id = {i}", f"UPDATE t SET {col} = {v} WHERE id = {i}",
                         f"UPDATE t SET {col} = {v}, a = a + 1 WHERE id BETWEEN {i} AND {i + r.randint(0, 40)}",
                         f"UPDATE t SET {col} = {v} WHERE a = {value(r)} AND b > {r.randint(0, 40)}",
                         f"UPDATE t SET {col} = {v} WHERE id BETWEEN {r.randint(1, n)} AND {r.randint(1, n)}"])
    if k < 0.96:
        lo = r.randint(1, n)
        return r.choice([f"DELETE FROM t WHERE id = {lo}",
                         f"DELETE FROM t WHERE id = {lo}",
                         f"DELETE FROM t WHERE id BETWEEN {lo} AND {lo + r.randint(0, 300)}",
                         f"DELETE FROM t WHERE a = {value(r)}",
                         f"DELETE FROM t WHERE b = {value(r)} AND c > {r.randint(0, 40)}"])
    if k < 0.962:
        return f"DELETE FROM t WHERE id % {r.randint(3, 9)} = 0"
    return r.choice(["BEGIN", "COMMIT", "ROLLBACK", "SELECT 1"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--steps", type=int, default=300)
    ap.add_argument("--rows", type=int, default=7000)
    a = ap.parse_args()
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.randint(a.rows * 3 // 5, a.rows)
        rows = ", ".join(f"({value(r)}, {value(r)}, {value(r)}, {text(r)})" for _ in range(n))
        sql = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b INTEGER, c REAL, d TEXT, e)",
               "CREATE INDEX t_a ON t (a)", "CREATE INDEX t_bc ON t (b, c)", "CREATE INDEX t_d ON t (d)",
               f"INSERT INTO t (a, b, c, d) VALUES {rows}",
               "CREATE TABLE s (x)", "INSERT INTO s VALUES (1), (2), (3.0), ('x1'), (NULL), (40)"]
        for _ in range(9):  # (an index is built when a lookup wants it the second time)
            sql.append(lookup(r))
        for _ in range(a.steps):
            sql.append(change(r, n + 50) if r.random() < 0.45 else lookup(r))
        if sql.count("BEGIN") > sql.count("COMMIT"):
            sql.append("COMMIT")
        p = subprocess.run([a.bin, "--json"], input=";\n".join(sql) + ";\n", capture_output=True, text=True)
        out = p.stdout.strip().split("\n")
        if p.returncode or len(out) != len(sql):
            print(f"seed {seed}: exit {p.returncode}, {len(out)} answers for {len(sql)}: {p.stderr[-800:]}")
            return 1
        db = sqlite3.connect(":memory:", isolation_level=None)
        depth = 0
        for st, got in zip(sql, out):
            if st == "BEGIN":
                if depth:
                    continue
                depth = 1
            if st in ("COMMIT", "ROLLBACK"):
                if not depth:
                    continue
                depth = 0
            try:
                cur = db.execute(st)
                ref = [list(x) for x in cur.fetchall()]
                ok_ref = True
            except sqlite3.Error:
                ref, ok_ref = None, False
            g = json.loads(got)
            if not st.startswith("SELECT"):
                if bool(g.get("ok")) != ok_ref:
                    bad += 1
                    print(f"seed {seed}: {st}\n  minidb {got[:200]}\n  sqlite ok={ok_ref}")
                continue
            total += 1
            rows_g = g.get("rows")
            if "ORDER BY" not in st and rows_g is not None and ref is not None:
                rows_g, ref = sorted(rows_g, key=repr), sorted(ref, key=repr)
            if rows_g != ref:
                bad += 1
                print(f"seed {seed}: {st}\n  minidb {json.dumps(rows_g)[:300]}\n  sqlite {json.dumps(ref)[:300]}")
                if bad > 5:
                    return 1
    print(f"{total} lookups, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
