#!/usr/bin/env python3
"""Aggregate window functions against Python's sqlite3: count/sum/total/
avg/min/max/group_concat and first_value/last_value/nth_value OVER (PARTITION BY … ORDER BY … frame) with
frames of every kind (ROWS, RANGE, GROUPS; UNBOUNDED / n PRECEDING,
CURRENT ROW, n / UNBOUNDED FOLLOWING; EXCLUDE …), NULLs and ties, over
random rows, also over GROUP BY groups. ROWS frames, group_concat and the
value functions order by a unique key last (SQLite leaves the order of peers open).
Rows are compared in the outer ORDER BY's order. Exit 1 on a
difference.

usage: tools/probe_window_agg.py [--bin ./minidb] [--seed 1] [--queries 300]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--queries", type=int, default=300)
    a = ap.parse_args()
    r = random.Random(a.seed)
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, p INTEGER, k INTEGER, x INTEGER, y REAL, s TEXT);"]
    rows = []
    for i in range(1, 41):
        rows.append(f"({i}, {r.choice(['NULL', '1', '2', '3'])}, {r.choice(['NULL', str(r.randint(0, 6))])}, "
                    f"{r.choice(['NULL', str(r.randint(-5, 20))])}, {r.choice(['NULL', repr(round(r.uniform(-2, 9), 1))])}, "
                    f"{r.choice(['NULL', repr(r.choice('abcd'))])})")
    setup.append("INSERT INTO t VALUES " + ", ".join(rows) + ";")

    def bound(start):
        k = r.random()
        if k < 0.2:
            return "UNBOUNDED PRECEDING" if start else "UNBOUNDED FOLLOWING"
        if k < 0.45:
            return "CURRENT ROW"
        return f"{r.randint(0, 3)} {r.choice(['PRECEDING', 'FOLLOWING'])}"

    qs = []
    for _ in range(a.queries):
        func = r.choice(["count(*)", "count(x)", "sum(x)", "total(y)", "avg(x)", "min(y)", "max(x)", "max(s)",
                         "sum(y)", "group_concat(x)", "group_concat(s, '-')", "first_value(x)",
                         "last_value(s)", "nth_value(x, 2)", "nth_value(y, 1)", "last_value(x)"])
        part = r.choice(["", "", "PARTITION BY p "])
        kind = r.choice(["", "", "ROWS", "RANGE", "GROUPS"])
        order = ""
        if r.random() < 0.85 or kind:
            desc = r.choice(["", " DESC", " NULLS LAST", " DESC NULLS FIRST"])
            if kind == "RANGE" and r.random() < 0.6:
                order = f"ORDER BY k{desc}"  # one key: offsets allowed
            else:
                order = f"ORDER BY {r.choice(['k', 'x', 'p'])}{desc}"
                if kind == "ROWS" or func.startswith(("group_concat", "first_", "last_", "nth_")):
                    order += ", id"
        frame = ""
        if kind:
            b1, b2 = bound(True), bound(False)
            frame = f" {kind} BETWEEN {b1} AND {b2}" if r.random() < 0.8 else f" {kind} {b1}"
            if r.random() < 0.2:
                frame += " EXCLUDE " + r.choice(["NO OTHERS", "CURRENT ROW", "GROUP", "TIES"])
        over = f"OVER ({part}{order}{frame})".replace("( ", "(")
        if r.random() < 0.15:
            qs.append(f"SELECT p, sum(x), {func.replace('x', 'sum(x)') if 'x' in func else func} {over.replace('k', 'p')} "
                      f"FROM t GROUP BY p ORDER BY p;")
        else:
            qs.append(f"SELECT id, {func} {over} FROM t ORDER BY id;")
    db = sqlite3.connect(":memory:")
    for s in setup:
        db.execute(s)
    out = subprocess.run([a.bin, "--json"], input="\n".join(setup + qs) + "\n", capture_output=True, text=True,
                         timeout=600).stdout.splitlines()[len(setup):]
    bad = skipped = 0
    for q, o in zip(qs, out):
        try:
            want = [list(x) for x in db.execute(q.rstrip(";"))]
        except sqlite3.Error as e:
            want = "error"
        g = json.loads(o)
        got = g["rows"] if g.get("ok") else "error"
        if want == "error" and got == "error":
            skipped += 1
            continue

        def close(u, v):
            if isinstance(u, float) and isinstance(v, (int, float)):
                return abs(u - v) <= 1e-9 * max(1.0, abs(u))
            return u == v
        same = want != "error" and got != "error" and len(want) == len(got) and all(
            len(x) == len(y) and all(close(p, q2) for p, q2 in zip(x, y)) for x, y in zip(want, got))
        if not same:
            bad += 1
            if bad <= 6:
                print("DIFF", q)
                print("   sqlite", want if want == "error" else want[:10])
                print("   minidb", got if got == "error" else got[:10], "" if g.get("ok") else g["error"]["message"])
    print(f"{len(qs)} queries ({skipped} errors in both), {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
