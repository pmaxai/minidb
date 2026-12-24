#!/usr/bin/env python3
"""Schema changes and value indexes across processes, against sqlite3.

A table of 5000 rows in a database file. Every statement runs in a
process of its own: indexes on expressions, with NOCASE, partial and
UNIQUE ones are made and dropped, columns and the table renamed, columns
added and dropped, rows changed; between them lookups that those indexes
answer from the file (cold_index.c). A view, a trigger and a table that
refers to it follow its names, some changes are made in a transaction that
is kept or rolled back. Each answer must be sqlite3's, and so the texts in
sqlite_master.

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

    def both(self, *script):
        """The statements of script in one process."""
        self.count += len(script)
        p = subprocess.run([self.bin, "--json", self.path], input=";\n".join(script) + ";", capture_output=True, text=True)
        lines = p.stdout.splitlines()
        if p.returncode or len(lines) != len(script):
            sys.exit(f"seed {self.seed}: {script}\n  exit {p.returncode}\n{p.stderr[-3000:]}")
        for sql, line in zip(script, lines):
            try:
                want, ok = [list(x) for x in self.lite.execute(sql).fetchall()], True
            except sqlite3.Error as e:
                want, ok = str(e), False
            got = json.loads(line)
            if got["ok"] != ok or (ok and sorted(map(repr, got.get("rows", []))) != sorted(map(repr, want))):
                sys.exit(f"seed {self.seed}: {script}: {sql}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")


def lookups(p, r, t, n):
    p.both(f"SELECT id FROM {t} WHERE lower({n['a']}) = 'n{r.randint(0, 520)}' LIMIT 100")
    p.both(f"SELECT id FROM {t} WHERE {n['c']} = 'C{r.randint(1, 5200)}' COLLATE NOCASE")
    p.both(f"SELECT id FROM {t} WHERE {n['b']} = 7 AND {n['a']} = 'N{r.choice([7, 47, 87, 3])}'")
    p.both(f"SELECT count(*), max(id) FROM {t} WHERE {n['b']} + 1 = {r.randint(0, 45)}")


def one_round(p, r):
    p.both("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT, b INT, c TEXT, d)")
    p.both("INSERT INTO t WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 5000) "
           "SELECT v, 'N' || (v % 500), v % 40, 'c' || v, v * 1.5 FROM g")
    n, t, indexes, added = {c: c for c in "abcd"}, "t", [], []
    if r.random() < 0.6:
        p.both("CREATE TABLE child (k INT REFERENCES t(id), w TEXT)")
        p.both("INSERT INTO child VALUES (5, 'x'), (6, 'y')")
    if r.random() < 0.6:
        p.both("CREATE VIEW low AS SELECT id, a AS name, b FROM t WHERE b < 5")
    if r.random() < 0.6:
        p.both("CREATE TABLE log (id INT, was TEXT)")
        p.both("CREATE TRIGGER tr AFTER UPDATE OF a ON t WHEN old.b = 7 BEGIN INSERT INTO log VALUES (old.id, old.a); END")
    for step in range(30):
        k, a, b, c = r.random(), n["a"], n["b"], n["c"]
        if r.random() < 0.15: # (in a transaction, with what comes of it)
            what = r.choice([f"ALTER TABLE {t} ADD COLUMN y{step}", f"ALTER TABLE {t} ADD COLUMN y{step} TEXT DEFAULT 'z'", f"ALTER TABLE {t} RENAME COLUMN {b} TO y{step}",
                             f"CREATE INDEX i{step} ON {t} ({b}, {a})", f"DROP INDEX IF EXISTS {r.choice(indexes or ['none'])}"])
            name = f"y{step}" if "ALTER" in what else b
            end = r.choice(["COMMIT", "COMMIT", "ROLLBACK"])
            p.both("BEGIN", what, f"SELECT id, {name} FROM {t} WHERE id IN (3, {r.randint(1, 5000)})", f"UPDATE {t} SET {name} = 3 WHERE id = {r.randint(1, 5000)}",
                   f"SELECT count(*), count({name}), sum(length({name})) FROM {t}", end, f"SELECT * FROM {t} WHERE id = {r.randint(1, 5000)}")
            if end == "COMMIT":
                if "RENAME" in what:
                    n["b"] = name
                elif "ADD" in what:
                    added.append(name)
                elif "DROP" in what:
                    indexes = [i for i in indexes if i != what.split()[-1]]
                else:
                    indexes.append(f"i{step}")
            continue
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
            how = r.choice([" DEFAULT 5", "", "", " TEXT", " INT DEFAULT NULL", " TEXT COLLATE NOCASE", " INT CHECK (x IS NULL OR x > 0)".replace("x", f"x{step}"), " NOT NULL", " INT REFERENCES child(k)",
                            f" AS ({b} * 2)", " INT DEFAULT (1 + 2)"])
            p.both(f"ALTER TABLE {t} ADD COLUMN x{step}{how}")
            if how != " NOT NULL":
                added.append(f"x{step}")
        elif k < 0.61 and added:
            x = r.choice(added)
            p.both(r.choice([f"CREATE INDEX i{step} ON {t} ({x}, {b})", f"SELECT id, {x} FROM {t} WHERE {x} IS NOT NULL AND id < 90", f"SELECT count(*), count({x}) FROM {t}"]))
        elif k < 0.63 and "d" in n:
            p.both(f"ALTER TABLE {t} DROP COLUMN {n.pop('d')}")
        elif k < 0.75:
            p.both(f"UPDATE {t} SET {a} = 'N' || {r.randint(0, 520)} WHERE id = {r.randint(1, 5000)}")
        elif k < 0.85:
            p.both(f"DELETE FROM {t} WHERE id BETWEEN {r.randint(1, 5000)} AND {r.randint(1, 5000)} AND id % 50 = 0")
        elif k < 0.95:
            p.both(f"INSERT INTO {t} (id, {a}, {b}, {c}) VALUES ({r.randint(5001, 90000)}, 'n{r.randint(0, 520)}', 7, 'C{r.randint(1, 9000)}')")
        elif k < 0.98 and added:
            p.both(f"UPDATE {t} SET {r.choice(added)} = {r.randint(1, 9)} WHERE id BETWEEN {r.randint(1, 5000)} AND {r.randint(1, 5000)} AND id % 9 = 1")
        else:
            p.both(f"UPDATE {t} SET {b} = {b} + 1 WHERE {b} = {r.randint(0, 40)}")
        if step % 2:
            lookups(p, r, t, n)
        if step % 7 == 6:
            p.both(f"SELECT * FROM {t} WHERE id % 97 = {step}")
            p.both("SELECT type, name, tbl_name, sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%'")
            p.both("PRAGMA integrity_check")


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
