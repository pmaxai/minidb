#!/usr/bin/env python3
"""Conditions of which a part is computed once and kept for the next rows
(IN lists as sets, functions of constants, subqueries), in statements that
evaluate them in memory of their own: one process per statement on a table
that stays in the file (ORDER BY … LIMIT along an index), joins by the hash
of an expression. Compared with sqlite3.

usage: tools/probe_cold_kept.py [--bin ./minidb] [--rounds 10] [--seed 1]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WORDS = [f"w{i}" for i in range(300)]


def quoted(r, n):
    return ", ".join(f"'{r.choice(WORDS)}'" for _ in range(n))


def condition(r):
    return r.choice([
        lambda: f"w IN ({quoted(r, r.randint(8, 40))})",
        lambda: f"w IN ({quoted(r, r.randint(8, 40))})",
        lambda: "a IN (" + ", ".join(str(r.randint(0, 3000)) for _ in range(r.randint(8, 60))) + ")",
        lambda: f"d > datetime('2024-0{r.randint(1, 9)}-15 10:00', '-{r.randint(1, 20)} days')",
        lambda: f"w = lower('W{r.randint(0, 299)}')",
        lambda: f"w > substr('zw{r.randint(0, 299)}', 2)",
        lambda: "w || 'x' IN (" + ", ".join(f"'{r.choice(WORDS)}' || 'x'" for _ in range(r.randint(8, 20))) + ")",
        lambda: f"d LIKE printf('%s-%02d%%', '2024', {r.randint(1, 12)})",
        lambda: "(k, w) IN (VALUES " + ", ".join(f"({r.randint(0, 3)}, '{r.choice(WORDS)}')" for _ in range(12)) + ")",
        lambda: f"a > (SELECT max(g) FROM s WHERE id < {r.randint(1, 5)})",
        lambda: f"w IN (SELECT lower(w) FROM s WHERE g < {r.randint(100, 2000)})",
    ])()


def query(r):
    part = r.random()
    where = " AND ".join(condition(r) for _ in range(r.randint(1, 2)))
    if part < 0.7:
        order = r.choice(["d, id", "d DESC, id DESC", "a, id", "a DESC, id", "id"])
        lead = f"k = {r.randint(0, 3)} AND " if r.random() < 0.7 else ""
        return f"SELECT id, w FROM t WHERE {lead}{where} ORDER BY {order} LIMIT {r.randint(1, 30)}"
    if part < 0.85:
        return f"SELECT count(*), sum(a) FROM t JOIN (SELECT id AS sid, lower(w) AS sw, g FROM s) ON sw = w AND {where} WHERE g > {r.randint(0, 2000)}"
    own = r.choice(["(SELECT max(g) FROM s) - z.g", "z.g + length(lower('ABC'))", f"CASE WHEN z.g IN ({', '.join(str(r.randint(0, 3000)) for _ in range(20))}) THEN 1 ELSE z.g END",
                    "coalesce((SELECT min(w) FROM s), 'x') || z.g"])
    return f"SELECT count(*), min(t.id) FROM t JOIN s z ON t.a = {own} WHERE t.k = {r.randint(0, 3)}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--steps", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.randint(4500, 9000)
        rows = [f"({i}, {r.randint(0, 3)}, {r.randint(0, 3000)}, '{r.choice(WORDS)}', "
                f"'2024-{r.randint(1, 12):02d}-{r.randint(1, 28):02d} 10:{r.randint(0, 59):02d}')" for i in range(1, n + 1)]
        setup = ["CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, a INT, w TEXT, d TEXT)", "CREATE TABLE s(id INTEGER PRIMARY KEY, w TEXT, g INT)"]
        setup += ["INSERT INTO t VALUES " + ", ".join(rows[i:i + 1500]) for i in range(0, n, 1500)]
        setup.append("INSERT INTO s VALUES " + ", ".join(f"({i}, '{r.choice(WORDS).upper()}', {r.randint(0, 3000)})" for i in range(1, 400)))
        setup += ["CREATE INDEX i1 ON t(k, d)", "CREATE INDEX i2 ON t(a)", "CREATE INDEX i3 ON t(lower(w), a)"][:r.randint(1, 3)]
        lite = sqlite3.connect(":memory:")
        for q in setup:
            lite.execute(q)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "x.db")
            subprocess.run([binary, path], input=";\n".join(setup) + ";", text=True, capture_output=True)
            for _ in range(a.steps):
                q = query(r)
                want = [list(x) for x in lite.execute(q).fetchall()]
                p = subprocess.run([binary, "--json", path], input=q + ";", text=True, capture_output=True)
                total += 1
                got = json.loads(p.stdout).get("rows") if p.returncode == 0 else f"exit {p.returncode} {p.stderr[-300:]}"
                if got != want:
                    bad += 1
                    print(f"seed {seed}: {q[:400]}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")
    print(f"{total} processes, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
