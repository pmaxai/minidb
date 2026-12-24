#!/usr/bin/env python3
"""Keyword searches with further conditions on tables that stay in the file, one
process per query: bounds of the rowid, other columns, the best k by rank of
which only a few pass, joins with a table of their documents. The rows
change now and then. Compared with sqlite3.

usage: tools/probe_fts_cold.py [--bin ./minidb] [--rounds 4] [--seed 1]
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
WORDS = [f"w{i}" for i in range(60)]


def text(r):
    return " ".join(WORDS[min(59, int(r.expovariate(0.15)))] for _ in range(r.randint(1, 30)))


def match(r):
    w = r.sample(WORDS[:30], r.choice([1, 1, 2, 2, 3]))
    q = r.choice([" ", " OR ", " AND ", " NOT "]).join(w)
    return r.choice([q, q, q, f"body : {w[0]}", f'"{w[0]} {w[-1]}"', f"{w[0]}*", f"NEAR({w[0]} {w[-1]}, 3)"])


def query(r, n):
    a, b = r.randint(1, n), r.randint(1, n)
    c = r.choice([f"f.rowid < {a}", f"f.rowid > {a}", f"f.rowid BETWEEN {min(a, b)} AND {max(a, b)}", "f.tag = 'a'", f"f.rowid <= {r.randint(1, 60)}", f"length(f.body) > {r.randint(1, 150)}",
                  f"f.rowid IN ({a}, {b}, {r.randint(1, 50)}, {r.randint(1, 50)})", "f.tag = 'none'", f"f.rowid % 97 = {r.randint(0, 96)}"])
    where = f"f MATCH '{match(r)}'" + (f" AND {c}" if r.random() < 0.85 else "")
    limit = f"LIMIT {r.choice([1, 5, 20, 100])}" + r.choice(["", "", f" OFFSET {r.choice([1, 7])}"])
    k = r.random()
    if k < 0.45:
        return f"SELECT f.rowid, round({r.choice(['f.rank', 'bm25(f)'])}, 6) FROM f WHERE {where} ORDER BY {r.choice(['rank', 'bm25(f)', 'rank DESC'])}, f.rowid {limit}"
    if k < 0.55:
        return f"SELECT f.rowid, snippet(f, 0, '[', ']', '..', 4) FROM f WHERE {where} ORDER BY rank, f.rowid {limit}"
    if k < 0.65:
        return f"SELECT count(*), max(f.rowid), min(f.tag) FROM f WHERE {where}"
    if k < 0.75:
        return f"SELECT f.rowid FROM f WHERE {where} ORDER BY f.rowid{r.choice(['', ' DESC'])} {limit}"
    d = r.choice(["d.grp = 3", f"d.id < {a}", f"d.grp IN (1, 2) AND d.id > {b}", "d.name IS NOT NULL", "d.grp = 77"])
    return (f"SELECT d.id, d.name, round(f.rank, 6) FROM f {r.choice(['JOIN', 'JOIN', 'LEFT JOIN'])} d ON d.id = f.rowid WHERE {where} AND {d} "
            f"ORDER BY {r.choice(['f.rank', 'f.rank', 'd.name'])}, d.id {limit}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--steps", type=int, default=120)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.randint(4500, 7000)
        s = ["CREATE VIRTUAL TABLE f USING fts5(body, tag)", "CREATE TABLE d (id INTEGER PRIMARY KEY, grp INT, name TEXT)"] + (["CREATE INDEX d_grp ON d (grp)"] if r.random() < 0.5 else [])
        for k in range(1, n + 1, 1000):
            ids = range(k, min(k + 1000, n + 1))
            s.append("INSERT INTO f (rowid, body, tag) VALUES " + ", ".join(f"({i}, '{text(r)}', '{r.choice('ab')}')" for i in ids))
            s.append("INSERT INTO d VALUES " + ", ".join(f"({i}, {i % 9}, 'n{i * 7919 % 10007}')" for i in ids))
        lite = sqlite3.connect(":memory:")
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "x.db")

            def run(sql):
                for q in sql:
                    lite.execute(q)
                p = subprocess.run([binary, path], input=";\n".join(sql) + ";", text=True, capture_output=True)
                if p.returncode:
                    sys.exit(f"seed {seed}: exit {p.returncode}: {p.stderr[-500:]}")

            run(s)
            for _ in range(a.steps):
                if r.random() < 0.05:
                    i = r.randint(1, n)
                    run([r.choice([f"UPDATE f SET body = '{text(r)}' WHERE rowid = {i}", f"DELETE FROM f WHERE rowid = {i}", f"INSERT INTO f (rowid, body, tag) VALUES ({r.randint(8000, 10 ** 6)}, '{text(r)}', 'a')"])])
                q = query(r, n)
                try:
                    want = [list(x) for x in lite.execute(q).fetchall()]
                except sqlite3.Error:
                    continue
                p = subprocess.run([binary, "--json", path], input=q + ";", text=True, capture_output=True)
                total += 1
                got = json.loads(p.stdout).get("rows", p.stdout[:300]) if p.returncode == 0 else f"exit {p.returncode} {p.stderr[-300:]}"
                if got != want:
                    bad += 1
                    print(f"seed {seed}: {q}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")
        lite.close()
    print(f"{total} processes, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
