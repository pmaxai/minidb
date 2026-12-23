#!/usr/bin/env python3
"""Schema changes and value indexes across processes, against sqlite3.

A table of 5000 rows in a database file. Every statement runs in a
process of its own: indexes on expressions, with NOCASE, partial and
UNIQUE ones are made and dropped, columns and the table renamed, columns
added and dropped, rows changed; between them lookups that those indexes
answer from the file (cold_index.c). Each answer must be sqlite3's.

  tools/probe_index_alter.py [--bin ./minidb] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Pair:
    def __init__(self, binary, path, seed):
        self.bin, self.path, self.seed = binary, path, seed
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.count = 0

    def both(self, sql):
        self.count += 1
        try:
            want, ok = [list(x) for x in self.lite.execute(sql).fetchall()], True
        except sqlite3.Error as e:
            want, ok = str(e), False
        p = subprocess.run([self.bin, "--json", self.path], input=sql + ";", capture_output=True, text=True)
        if p.returncode:
            sys.exit(f"seed {self.seed}: {sql}\n  exit {p.returncode}\n{p.stderr[-3000:]}")
        got = json.loads(p.stdout.splitlines()[-1])
        if got["ok"] != ok or (ok and sorted(map(repr, got.get("rows", []))) != sorted(map(repr, want))):
            sys.exit(f"seed {self.seed}: {sql}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")


def lookups(p, r, t, n):
    p.both(f"SELECT id FROM {t} WHERE lower({n['a']}) = 'n{r.randint(0, 520)}' LIMIT 100")
    p.both(f"SELECT id FROM {t} WHERE {n['c']} = 'C{r.randint(1, 5200)}' COLLATE NOCASE")
    p.both(f"SELECT id FROM {t} WHERE {n['b']} = 7 AND {n['a']} = 'N{r.choice([7, 47, 87, 3])}'")
    p.both(f"SELECT count(*), max(id) FROM {t} WHERE {n['b']} + 1 = {r.randint(0, 45)}")


def one_round(p, r):
    p.both("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT, b INT, c TEXT, d)")
    p.both("INSERT INTO t WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 5000) "
           "SELECT v, 'N' || (v % 500), v % 40, 'c' || v, v * 1.5 FROM g")
    n, t, indexes = {c: c for c in "abcd"}, "t", []
    for step in range(25):
        k, a, b, c = r.random(), n["a"], n["b"], n["c"]
        if k < 0.3:
            items = r.choice([f"(lower({a}))", f"(lower({a}), {b})", f"({c} COLLATE NOCASE)", f"({a}) WHERE {b} = 7", f"({b} + 1)",
                              f"(lower({c}), id)", f"(lower({c}))", f"({c}) WHERE {b} = 7"])
            p.both(f"CREATE {r.choice(['', 'UNIQUE '])}INDEX i{step} ON {t} {items}")
            indexes.append(f"i{step}")
        elif k < 0.4 and indexes:
            p.both(f"DROP INDEX IF EXISTS {indexes.pop(r.randrange(len(indexes)))}")
        elif k < 0.5:
            w = r.choice("abc")
            p.both(f"ALTER TABLE {t} RENAME COLUMN {n[w]} TO {w}{step}")
            n[w] = f"{w}{step}"
        elif k < 0.55:
            p.both(f"ALTER TABLE {t} RENAME TO t{step}")
            t = f"t{step}"
        elif k < 0.6:
            p.both(f"ALTER TABLE {t} ADD COLUMN x{step} DEFAULT 5")
        elif k < 0.63 and "d" in n:
            p.both(f"ALTER TABLE {t} DROP COLUMN {n.pop('d')}")
        elif k < 0.75:
            p.both(f"UPDATE {t} SET {a} = 'N' || {r.randint(0, 520)} WHERE id = {r.randint(1, 5000)}")
        elif k < 0.85:
            p.both(f"DELETE FROM {t} WHERE id BETWEEN {r.randint(1, 5000)} AND {r.randint(1, 5000)} AND id % 50 = 0")
        elif k < 0.95:
            p.both(f"INSERT INTO {t} (id, {a}, {b}, {c}) VALUES ({r.randint(5001, 90000)}, 'n{r.randint(0, 520)}', 7, 'C{r.randint(1, 9000)}')")
        else:
            p.both(f"UPDATE {t} SET {b} = {b} + 1 WHERE {b} = {r.randint(0, 40)}")
        if step % 2:
            lookups(p, r, t, n)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=25)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        with tempfile.TemporaryDirectory() as tmp:
            p = Pair(os.path.abspath(a.bin), os.path.join(tmp, "x.db"), seed)
            one_round(p, random.Random(seed))
            total += p.count
    print(f"{total} statements, 0 differ")


if __name__ == "__main__":
    main()
